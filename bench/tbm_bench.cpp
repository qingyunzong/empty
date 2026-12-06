#include "tbm/heap_scan.hpp"

#include <cstdlib>
#include <chrono>
#include <iomanip>
#include <iostream>

namespace {

using namespace tbm;

bool bench_predicate_a(const HeapTuple& tuple) {
    return (tuple.code & 1U) == 0;
}

bool bench_predicate_b(const HeapTuple& tuple) {
    return tuple.value >= 128U;
}

bool bench_predicate_and(const HeapTuple& tuple) {
    return bench_predicate_a(tuple) && bench_predicate_b(tuple);
}

bool bench_predicate_or(const HeapTuple& tuple) {
    return bench_predicate_a(tuple) || bench_predicate_b(tuple);
}

void print_row(const char* operation, std::size_t budget,
               const TIDBitmap& bitmap, const ScanReport& report,
               const std::vector<TID>& expected, bool correct) {
    const BitmapStats stats = bitmap.stats();
    std::cout << std::right << std::setw(5) << operation << ' '
              << std::setw(7) << budget << " bytes | "
              << "tracked=" << std::setw(7) << stats.tracked_bytes << " | "
              << "exact=" << std::setw(3) << stats.exact_pages << ' '
              << "lossy_pages=" << std::setw(5) << stats.lossy_pages << ' '
              << "chunks=" << std::setw(3) << stats.lossy_chunk_records << ' '
              << "ranges=" << std::setw(2) << stats.lossy_range_records << ' '
              << "rounds=" << std::setw(3) << stats.downgrade_rounds << " | "
              << "recheck_pages=" << std::setw(4)
              << report.counters.recheck_page_triggers << ' '
              << "tuple_checks=" << std::setw(6)
              << report.counters.tuple_rechecks << " | "
              << "rows=" << std::setw(6) << report.matches.size() << '/'
              << std::setw(6) << expected.size() << ' '
              << (correct ? "OK" : "MISMATCH") << '\n';
}

}  // namespace

int main() {
    constexpr std::uint32_t page_count = 256;
    constexpr std::uint32_t offsets_per_page = 64;
    const std::size_t budgets[] = {64U, 128U, 256U, 1024U, 65536U};

    SyntheticHeap heap(page_count, offsets_per_page, 20261207ULL);
    std::cout << "TBM lossy bitmap heap scan benchmark\n";
    std::cout << "heap: " << page_count << " pages x "
              << offsets_per_page << " offsets = "
              << static_cast<std::uint64_t>(page_count) *
                     offsets_per_page
              << " tuples\n";

    int failures = 0;
    const auto start = std::chrono::steady_clock::now();

    for (std::size_t budget : budgets) {
        TIDBitmap index_a(budget);
        TIDBitmap index_b(budget);

        for (BlockNumber block = 0; block < heap.block_count(); ++block) {
            const HeapPage& page = heap.page(block);
            for (std::size_t index = 0; index < page.tuples.size();
                 ++index) {
                const HeapTuple& tuple = page.tuples[index];
                const OffsetNumber offset =
                    static_cast<OffsetNumber>(index + 1U);
                if (tuple.visible && bench_predicate_a(tuple)) {
                    index_a.add(block, offset);
                }
                if (tuple.visible && bench_predicate_b(tuple)) {
                    index_b.add(block, offset);
                }
            }
        }

        if (index_a.memory_bytes() > budget ||
            index_b.memory_bytes() > budget) {
            std::cerr << "input memory budget violation at " << budget
                      << '\n';
            ++failures;
        }

        TIDBitmap and_bitmap = TBMIntersect(index_a, index_b, budget);
        TIDBitmap or_bitmap = TBMUnion(index_a, index_b, budget);

        ScanReport and_report =
            scan_bitmap_heap(heap, and_bitmap, bench_predicate_and);
        std::vector<TID> and_expected =
            brute_force_scan(heap, bench_predicate_and);
        const bool and_correct =
            tid_vectors_equal(and_report.matches, and_expected) &&
            and_bitmap.memory_bytes() <= budget;
        print_row("AND", budget, and_bitmap, and_report, and_expected,
                  and_correct);
        if (!and_correct) {
            ++failures;
        }

        ScanReport or_report =
            scan_bitmap_heap(heap, or_bitmap, bench_predicate_or);
        std::vector<TID> or_expected =
            brute_force_scan(heap, bench_predicate_or);
        const bool or_correct =
            tid_vectors_equal(or_report.matches, or_expected) &&
            or_bitmap.memory_bytes() <= budget;
        print_row("OR", budget, or_bitmap, or_report, or_expected,
                  or_correct);
        if (!or_correct) {
            ++failures;
        }
    }

    TIDBitmap cascade(128);
    for (BlockNumber block = 0; block < 64; ++block) {
        for (OffsetNumber offset = 1; offset <= 64; ++offset) {
            cascade.add(block, offset);
        }
    }
    const BitmapStats cascade_stats = cascade.stats();
    std::cout << "cascade: tracked=" << cascade_stats.tracked_bytes
              << "/128 exact=" << cascade_stats.exact_pages
              << " lossy_pages=" << cascade_stats.lossy_pages
              << " rounds=" << cascade_stats.downgrade_rounds
              << " downgraded=" << cascade_stats.downgraded_exact_pages
              << '\n';
    if (cascade.memory_bytes() > 128 ||
        cascade_stats.downgraded_exact_pages < 60) {
        std::cerr << "cascade invariant failed\n";
        ++failures;
    }

    const auto finish = std::chrono::steady_clock::now();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(finish - start)
            .count();
    std::cout << "elapsed: " << elapsed_ms << " ms\n";

    if (failures != 0) {
        std::cerr << "tbm_bench failed with " << failures
                  << " validation errors\n";
        return EXIT_FAILURE;
    }

    std::cout << "tbm_bench: all brute-force comparisons passed\n";
    return EXIT_SUCCESS;
}
