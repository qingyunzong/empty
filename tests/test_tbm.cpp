#include "tbm/heap_scan.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace tbm;

#define REQUIRE(...)                                                        \
    do {                                                                    \
        if (!(__VA_ARGS__)) {                                               \
            std::cerr << "REQUIRE failed: " #__VA_ARGS__ << " at "         \
                      << __FILE__ << ':' << __LINE__ << '\n';               \
            std::abort();                                                   \
        }                                                                   \
    } while (false)

struct PageRecord {
    BlockNumber block = 0;
    bool lossy = false;
    bool recheck = false;
    std::vector<OffsetNumber> offsets;
};

std::vector<PageRecord> collect_pages(const TIDBitmap& bitmap) {
    std::vector<PageRecord> pages;
    auto cursor = bitmap.pages();
    TIDBitmap::PageCursor::Page page;
    while (cursor.next(page)) {
        PageRecord record;
        record.block = page.block;
        record.lossy = page.lossy;
        record.recheck = page.recheck;
        if (page.offsets != nullptr) {
            record.offsets = page.offsets->offsets();
        }
        pages.push_back(std::move(record));
    }
    return pages;
}

std::vector<BlockNumber> page_blocks(const std::vector<PageRecord>& pages) {
    std::vector<BlockNumber> blocks;
    blocks.reserve(pages.size());
    for (const PageRecord& page : pages) {
        blocks.push_back(page.block);
    }
    return blocks;
}

bool predicate_a(const HeapTuple& tuple) {
    return (tuple.code & 1U) == 0;
}

bool predicate_b(const HeapTuple& tuple) {
    return tuple.value >= 128U;
}

bool predicate_and(const HeapTuple& tuple) {
    return predicate_a(tuple) && predicate_b(tuple);
}

bool predicate_or(const HeapTuple& tuple) {
    return predicate_a(tuple) || predicate_b(tuple);
}

void test_exact_insert_order_and_deduplication() {
    TIDBitmap bitmap(4096);
    bitmap.add(5, 3);
    bitmap.add(1, 2);
    bitmap.add(5, 1);
    bitmap.add(2, 100);
    bitmap.add(1, 2);

    REQUIRE(bitmap.memory_bytes() <= bitmap.max_bytes());
    REQUIRE(bitmap.exact_page_count() == 3);
    REQUIRE(bitmap.lossy_page_count() == 0);
    REQUIRE(bitmap.has_exact_tid(1, 2));
    REQUIRE(bitmap.has_exact_tid(5, 1));
    REQUIRE(!bitmap.has_exact_tid(5, 2));

    const std::vector<PageRecord> pages = collect_pages(bitmap);
    REQUIRE(page_blocks(pages) ==
            std::vector<BlockNumber>{1, 2, 5});
    REQUIRE(pages[0].offsets == std::vector<OffsetNumber>{2});
    REQUIRE(pages[1].offsets == std::vector<OffsetNumber>{100});
    REQUIRE(pages[2].offsets ==
            std::vector<OffsetNumber>{1, 3});
    REQUIRE(!pages[0].lossy && !pages[0].recheck);
    REQUIRE(!pages[2].lossy && !pages[2].recheck);
}

void test_lossy_chunk_grouping_and_order() {
    TIDBitmap bitmap(4096);
    bitmap.mark_lossy(7);
    bitmap.mark_lossy(63);
    bitmap.mark_lossy(64);

    const BitmapStats stats = bitmap.stats();
    REQUIRE(stats.lossy_chunk_records == 2);
    REQUIRE(stats.lossy_pages == 3);
    REQUIRE(bitmap.memory_bytes() <= bitmap.max_bytes());

    const std::vector<PageRecord> pages = collect_pages(bitmap);
    REQUIRE(page_blocks(pages) ==
            std::vector<BlockNumber>{7, 63, 64});
    for (const PageRecord& page : pages) {
        REQUIRE(page.lossy);
        REQUIRE(page.recheck);
        REQUIRE(page.offsets.empty());
    }

    TIDBitmap range_bitmap(8);
    range_bitmap.mark_lossy(0);
    REQUIRE(range_bitmap.lossy_range_count() == 1);
    range_bitmap.mark_lossy(100);
    const std::vector<PageRecord> range_pages = collect_pages(range_bitmap);
    REQUIRE(range_pages.size() == 101);
    REQUIRE(range_pages.front().block == 0);
    REQUIRE(range_pages.back().block == 100);
    for (BlockNumber index = 0; index < 101; ++index) {
        REQUIRE(range_pages[index].block == index);
        REQUIRE(range_pages[index].lossy);
    }
}

void test_multi_round_downgrade_cascade(std::size_t budget,
                                       std::size_t expected_exact_pages,
                                       std::uint64_t expected_lossy_pages) {
    TIDBitmap bitmap(budget);

    for (BlockNumber block = 0; block < 32; ++block) {
        for (OffsetNumber offset = 1; offset <= 64; ++offset) {
            bitmap.add(block, offset);
        }
    }

    REQUIRE(bitmap.memory_bytes() <= budget);
    REQUIRE(bitmap.exact_page_count() == expected_exact_pages);
    REQUIRE(bitmap.lossy_page_count() == expected_lossy_pages);
    REQUIRE(bitmap.downgrade_rounds() >= 20);
    REQUIRE(bitmap.downgraded_exact_pages() >= 20);

    const std::vector<PageRecord> pages = collect_pages(bitmap);
    REQUIRE(pages.size() == 32);
    for (BlockNumber index = 0; index < 32; ++index) {
        REQUIRE(pages[index].block == index);
    }

    if (budget == 256U) {
        for (BlockNumber index = 0; index < 29; ++index) {
            REQUIRE(pages[index].lossy);
        }
        for (BlockNumber index = 30; index < 32; ++index) {
            REQUIRE(!pages[index].lossy);
            REQUIRE(pages[index].offsets.size() == 64);
        }
    } else if (budget == 128U) {
        for (BlockNumber index = 0; index < 31; ++index) {
            REQUIRE(pages[index].lossy);
        }
        REQUIRE(!pages[31].lossy);
        REQUIRE(pages[31].offsets.size() == 64);
    } else if (budget == 8U) {
        for (const PageRecord& page : pages) {
            REQUIRE(page.lossy);
        }
        REQUIRE(bitmap.lossy_range_count() == 1);
    }
}

void test_zero_budget_universal_fallback() {
    TIDBitmap bitmap(0);
    bitmap.add(0, 1);
    REQUIRE(bitmap.universal_lossy());
    REQUIRE(bitmap.memory_bytes() == 0);

    SyntheticHeap heap(32, 64, 987654321ULL);
    ScanReport report =
        scan_bitmap_heap(heap, bitmap, [](const HeapTuple&) { return true; });
    std::vector<TID> expected =
        brute_force_scan(heap, [](const HeapTuple&) { return true; });

    REQUIRE(tid_vectors_equal(report.matches, expected));
    REQUIRE(report.counters.lossy_pages == heap.block_count());
    REQUIRE(report.counters.recheck_page_triggers == heap.block_count());
    REQUIRE(report.counters.tuple_rechecks == expected.size());
    REQUIRE(report.counters.emitted_tuples == expected.size());
}

void test_all_four_combinations_for_union_and_intersect() {
    TIDBitmap exact_a(4096);
    exact_a.add(10, 1);
    exact_a.add(10, 5);
    exact_a.add(20, 2);

    TIDBitmap exact_b(4096);
    exact_b.add(10, 5);
    exact_b.add(10, 9);
    exact_b.add(30, 1);

    TIDBitmap lossy_a(4096);
    lossy_a.mark_lossy(10);
    lossy_a.mark_lossy(20);

    TIDBitmap lossy_b(4096);
    lossy_b.mark_lossy(10);
    lossy_b.mark_lossy(30);

    const TIDBitmap union_ee = TBMUnion(exact_a, exact_b, 4096);
    std::vector<PageRecord> union_pages = collect_pages(union_ee);
    REQUIRE(page_blocks(union_pages) ==
            std::vector<BlockNumber>{10, 20, 30});
    REQUIRE(!union_pages[0].lossy && !union_pages[0].recheck);
    REQUIRE(union_pages[0].offsets ==
            std::vector<OffsetNumber>{1, 5, 9});
    REQUIRE(union_pages[1].offsets == std::vector<OffsetNumber>{2});
    REQUIRE(union_pages[2].offsets == std::vector<OffsetNumber>{1});

    const TIDBitmap union_el = TBMUnion(exact_a, lossy_b, 4096);
    union_pages = collect_pages(union_el);
    REQUIRE(page_blocks(union_pages) ==
            std::vector<BlockNumber>{10, 20, 30});
    REQUIRE(union_pages[0].lossy);
    REQUIRE(!union_pages[1].lossy);
    REQUIRE(union_pages[1].offsets == std::vector<OffsetNumber>{2});
    REQUIRE(union_pages[2].lossy);

    const TIDBitmap union_le = TBMUnion(lossy_a, exact_b, 4096);
    union_pages = collect_pages(union_le);
    REQUIRE(page_blocks(union_pages) ==
            std::vector<BlockNumber>{10, 20, 30});
    REQUIRE(union_pages[0].lossy);
    REQUIRE(union_pages[1].lossy);
    REQUIRE(!union_pages[2].lossy);
    REQUIRE(union_pages[2].offsets == std::vector<OffsetNumber>{1});

    const TIDBitmap union_ll = TBMUnion(lossy_a, lossy_b, 4096);
    union_pages = collect_pages(union_ll);
    REQUIRE(page_blocks(union_pages) ==
            std::vector<BlockNumber>{10, 20, 30});
    for (const PageRecord& page : union_pages) {
        REQUIRE(page.lossy);
    }

    const TIDBitmap intersect_ee = TBMIntersect(exact_a, exact_b, 4096);
    std::vector<PageRecord> intersect_pages =
        collect_pages(intersect_ee);
    REQUIRE(intersect_pages.size() == 1);
    REQUIRE(intersect_pages[0].block == 10);
    REQUIRE(!intersect_pages[0].lossy);
    REQUIRE(!intersect_pages[0].recheck);
    REQUIRE(intersect_pages[0].offsets ==
            std::vector<OffsetNumber>{5});

    const TIDBitmap intersect_el =
        TBMIntersect(exact_a, lossy_b, 4096);
    intersect_pages = collect_pages(intersect_el);
    REQUIRE(intersect_pages.size() == 1);
    REQUIRE(intersect_pages[0].block == 10);
    REQUIRE(!intersect_pages[0].lossy);
    REQUIRE(intersect_pages[0].recheck);
    REQUIRE(intersect_pages[0].offsets ==
            std::vector<OffsetNumber>{1, 5});

    const TIDBitmap intersect_le =
        TBMIntersect(lossy_a, exact_b, 4096);
    intersect_pages = collect_pages(intersect_le);
    REQUIRE(intersect_pages.size() == 1);
    REQUIRE(intersect_pages[0].block == 10);
    REQUIRE(!intersect_pages[0].lossy);
    REQUIRE(intersect_pages[0].recheck);
    REQUIRE(intersect_pages[0].offsets ==
            std::vector<OffsetNumber>{5, 9});

    const TIDBitmap intersect_ll =
        TBMIntersect(lossy_a, lossy_b, 4096);
    intersect_pages = collect_pages(intersect_ll);
    REQUIRE(intersect_pages.size() == 1);
    REQUIRE(intersect_pages[0].block == 10);
    REQUIRE(intersect_pages[0].lossy);
    REQUIRE(intersect_pages[0].recheck);

    TIDBitmap recheck_left(4096);
    recheck_left.add(7, 1, true);
    recheck_left.add(7, 2);
    TIDBitmap recheck_right(4096);
    recheck_right.add(7, 2);
    recheck_right.add(7, 3, true);

    const TIDBitmap recheck_intersect =
        TBMIntersect(recheck_left, recheck_right, 4096);
    intersect_pages = collect_pages(recheck_intersect);
    REQUIRE(intersect_pages.size() == 1);
    REQUIRE(intersect_pages[0].offsets ==
            std::vector<OffsetNumber>{2});
    REQUIRE(intersect_pages[0].recheck);

    const TIDBitmap recheck_union =
        TBMUnion(recheck_left, recheck_right, 4096);
    union_pages = collect_pages(recheck_union);
    REQUIRE(union_pages.size() == 1);
    REQUIRE(union_pages[0].offsets ==
            std::vector<OffsetNumber>{1, 2, 3});
    REQUIRE(union_pages[0].recheck);

    TIDBitmap zero_budget(0);
    zero_budget.add(0, 1);
    TIDBitmap small_exact(4096);
    small_exact.add(5, 1);
    small_exact.add(5, 2);

    const TIDBitmap universal_intersect =
        TBMIntersect(zero_budget, small_exact, 4096);
    intersect_pages = collect_pages(universal_intersect);
    REQUIRE(intersect_pages.size() == 1);
    REQUIRE(intersect_pages[0].block == 5);
    REQUIRE(!intersect_pages[0].lossy);
    REQUIRE(intersect_pages[0].recheck);
    REQUIRE(intersect_pages[0].offsets ==
            std::vector<OffsetNumber>{1, 2});

    const TIDBitmap universal_union =
        TBMUnion(zero_budget, small_exact, 4096);
    REQUIRE(universal_union.universal_lossy());

    TIDBitmap finite_lossy(4096);
    finite_lossy.mark_lossy(5);
    const TIDBitmap universal_intersect_lossy =
        TBMIntersect(zero_budget, finite_lossy, 4096);
    intersect_pages = collect_pages(universal_intersect_lossy);
    REQUIRE(intersect_pages.size() == 1);
    REQUIRE(intersect_pages[0].block == 5);
    REQUIRE(intersect_pages[0].lossy);
}

void test_randomized_bruteforce_against_full_scan() {
    constexpr std::uint32_t page_count = 96;
    constexpr std::uint32_t offsets_per_page = 32;
    const std::size_t budgets[] = {0U, 8U, 16U, 32U, 64U,
                                   128U, 256U, 1024U, 65536U};

    std::uint64_t total_recheck_pages = 0;
    std::uint64_t total_tuple_rechecks = 0;
    std::uint64_t total_lossy_pages = 0;

    for (std::uint64_t seed = 1; seed <= 12; ++seed) {
        SyntheticHeap heap(page_count, offsets_per_page,
                           seed * 7919ULL + 13ULL);

        for (std::size_t budget : budgets) {
            TIDBitmap index_a(budget);
            TIDBitmap index_b(budget);

            for (BlockNumber block = 0; block < heap.block_count();
                 ++block) {
                const HeapPage& page = heap.page(block);
                for (std::size_t index = 0; index < page.tuples.size();
                     ++index) {
                    const HeapTuple& tuple = page.tuples[index];
                    const OffsetNumber offset =
                        static_cast<OffsetNumber>(index + 1U);
                    if (tuple.visible && predicate_a(tuple)) {
                        index_a.add(block, offset);
                    }
                    if (tuple.visible && predicate_b(tuple)) {
                        index_b.add(block, offset);
                    }
                }
            }

            REQUIRE(index_a.memory_bytes() <= budget);
            REQUIRE(index_b.memory_bytes() <= budget);

            TIDBitmap and_bitmap =
                TBMIntersect(index_a, index_b, budget);
            TIDBitmap or_bitmap = TBMUnion(index_a, index_b, budget);
            REQUIRE(and_bitmap.memory_bytes() <= budget);
            REQUIRE(or_bitmap.memory_bytes() <= budget);

            ScanReport and_report =
                scan_bitmap_heap(heap, and_bitmap, predicate_and);
            std::vector<TID> and_expected =
                brute_force_scan(heap, predicate_and);
            if (!tid_vectors_equal(and_report.matches, and_expected)) {
                std::cerr << "AND mismatch seed=" << seed
                          << " budget=" << budget
                          << " actual=" << and_report.matches.size()
                          << " expected=" << and_expected.size() << '\n';
                std::abort();
            }

            ScanReport or_report =
                scan_bitmap_heap(heap, or_bitmap, predicate_or);
            std::vector<TID> or_expected =
                brute_force_scan(heap, predicate_or);
            if (!tid_vectors_equal(or_report.matches, or_expected)) {
                std::cerr << "OR mismatch seed=" << seed
                          << " budget=" << budget
                          << " actual=" << or_report.matches.size()
                          << " expected=" << or_expected.size() << '\n';
                std::abort();
            }

            total_recheck_pages +=
                and_report.counters.recheck_page_triggers +
                or_report.counters.recheck_page_triggers;
            total_tuple_rechecks +=
                and_report.counters.tuple_rechecks +
                or_report.counters.tuple_rechecks;
            total_lossy_pages += and_report.counters.lossy_pages +
                                 or_report.counters.lossy_pages;
        }
    }

    REQUIRE(total_recheck_pages > 0);
    REQUIRE(total_tuple_rechecks > 0);
    REQUIRE(total_lossy_pages > 0);
    std::cout << "randomized brute-force cases passed: 108 bitmap cases; "
                 "recheck_pages="
              << total_recheck_pages
              << " tuple_rechecks=" << total_tuple_rechecks
              << " lossy_page_scans=" << total_lossy_pages << '\n';
}

void test_memory_invariant_after_every_insert() {
    const std::size_t budgets[] = {1U, 2U, 4U, 8U, 16U, 32U,
                                   64U, 128U, 256U, 1024U};
    std::uint64_t state = 0x123456789abcdef0ULL;
    auto random_value = [&state]() -> std::uint64_t {
        state += 0x9e3779b97f4a7c15ULL;
        std::uint64_t value = state;
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
        return value ^ (value >> 31);
    };

    for (std::size_t budget : budgets) {
        TIDBitmap bitmap(budget);
        for (std::uint32_t insertion = 0; insertion < 1200;
             ++insertion) {
            const BlockNumber block =
                static_cast<BlockNumber>(random_value() % 512U);
            const OffsetNumber offset =
                static_cast<OffsetNumber>(random_value() % 300U + 1U);
            bitmap.add(block, offset);
            REQUIRE(bitmap.memory_bytes() <= budget);
        }

        if (budget <= 256U) {
            REQUIRE(bitmap.downgraded_exact_pages() > 0);
        }

        if (!bitmap.universal_lossy()) {
            const std::vector<PageRecord> pages = collect_pages(bitmap);
            for (std::size_t index = 1; index < pages.size(); ++index) {
                REQUIRE(pages[index - 1].block < pages[index].block);
            }
        } else {
            REQUIRE(bitmap.memory_bytes() == 0);
        }
    }
}

void test_scanner_statistics_are_consistent() {
    SyntheticHeap heap(4, 8, 424242ULL);
    TIDBitmap bitmap(4096);
    bitmap.add(0, 1);
    bitmap.add(0, 2, true);
    bitmap.mark_lossy(3);

    ScanReport report =
        scan_bitmap_heap(heap, bitmap, [](const HeapTuple& tuple) {
            return tuple.value > 0;
        });

    REQUIRE(report.counters.page_results == 2);
    REQUIRE(report.counters.exact_pages == 1);
    REQUIRE(report.counters.exact_recheck_pages == 1);
    REQUIRE(report.counters.lossy_pages == 1);
    REQUIRE(report.counters.recheck_page_triggers == 2);
    REQUIRE(report.counters.tuple_rechecks >= 1);
    REQUIRE(report.matches.size() == report.counters.emitted_tuples);
}

}  // namespace

int main() {
    test_exact_insert_order_and_deduplication();
    test_lossy_chunk_grouping_and_order();
    test_multi_round_downgrade_cascade(256U, 2U, 30U);
    test_multi_round_downgrade_cascade(128U, 1U, 31U);
    test_multi_round_downgrade_cascade(8U, 0U, 32U);
    test_zero_budget_universal_fallback();
    test_all_four_combinations_for_union_and_intersect();
    test_memory_invariant_after_every_insert();
    test_scanner_statistics_are_consistent();
    test_randomized_bruteforce_against_full_scan();

    std::cout << "tbm_tests: all tests passed\n";
    return 0;
}
