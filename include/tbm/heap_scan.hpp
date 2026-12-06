#ifndef TBM_HEAP_SCAN_HPP
#define TBM_HEAP_SCAN_HPP

#include "tbm/tbm.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace tbm {

struct HeapTuple {
    std::uint32_t code = 0;
    std::uint32_t value = 0;
    bool visible = true;
};

struct HeapPage {
    std::vector<HeapTuple> tuples;
};

class SyntheticHeap {
public:
    SyntheticHeap(std::uint32_t page_count,
                  std::uint32_t offsets_per_page,
                  std::uint64_t seed)
        : offsets_per_page_(offsets_per_page) {
        std::uint64_t state = seed == 0 ? 1U : seed;
        auto random_value = [&state]() -> std::uint64_t {
            state += 0x9e3779b97f4a7c15ULL;
            std::uint64_t z = state;
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
            return z ^ (z >> 31);
        };

        pages_.reserve(page_count);
        for (std::uint32_t block = 0; block < page_count; ++block) {
            HeapPage page;
            page.tuples.reserve(offsets_per_page);
            for (std::uint32_t offset = 0; offset < offsets_per_page;
                 ++offset) {
                HeapTuple tuple;
                tuple.visible = (random_value() % 100U) >= 8U;
                tuple.code =
                    static_cast<std::uint32_t>(random_value() % 7U);
                tuple.value =
                    static_cast<std::uint32_t>(random_value() % 257U);
                page.tuples.push_back(tuple);
            }
            pages_.push_back(std::move(page));
        }
    }

    BlockNumber block_count() const noexcept {
        return static_cast<BlockNumber>(pages_.size());
    }

    OffsetNumber offsets_per_page() const noexcept {
        return static_cast<OffsetNumber>(offsets_per_page_);
    }

    const HeapPage& page(BlockNumber block) const {
        return pages_.at(static_cast<std::size_t>(block));
    }

private:
    std::vector<HeapPage> pages_;
    std::uint32_t offsets_per_page_;
};

struct ScanCounters {
    std::uint64_t page_results = 0;
    std::uint64_t exact_pages = 0;
    std::uint64_t exact_recheck_pages = 0;
    std::uint64_t lossy_pages = 0;
    std::uint64_t recheck_page_triggers = 0;
    std::uint64_t tuples_fetched = 0;
    std::uint64_t tuple_rechecks = 0;
    std::uint64_t emitted_tuples = 0;
};

struct ScanReport {
    std::vector<TID> matches;
    ScanCounters counters;
};

template <class Predicate>
std::vector<TID> brute_force_scan(const SyntheticHeap& heap,
                                  Predicate predicate) {
    std::vector<TID> matches;
    for (BlockNumber block = 0; block < heap.block_count(); ++block) {
        const HeapPage& page = heap.page(block);
        for (std::size_t index = 0; index < page.tuples.size(); ++index) {
            const HeapTuple& tuple = page.tuples[index];
            if (tuple.visible && predicate(tuple)) {
                matches.push_back(TID{
                    block, static_cast<OffsetNumber>(index + 1U)});
            }
        }
    }
    return matches;
}

template <class Predicate>
void scan_full_lossy_page(const SyntheticHeap& heap, BlockNumber block,
                          Predicate predicate, ScanCounters& counters,
                          std::vector<TID>& matches) {
    const HeapPage& page = heap.page(block);
    ++counters.lossy_pages;
    ++counters.recheck_page_triggers;

    for (std::size_t index = 0; index < page.tuples.size(); ++index) {
        const HeapTuple& tuple = page.tuples[index];
        ++counters.tuples_fetched;
        if (!tuple.visible) {
            continue;
        }

        ++counters.tuple_rechecks;
        if (predicate(tuple)) {
            matches.push_back(
                TID{block, static_cast<OffsetNumber>(index + 1U)});
            ++counters.emitted_tuples;
        }
    }
}

template <class Predicate>
ScanReport scan_bitmap_heap(const SyntheticHeap& heap,
                             const TIDBitmap& bitmap,
                             Predicate predicate) {
    ScanReport report;

    if (bitmap.universal_lossy()) {
        for (BlockNumber block = 0; block < heap.block_count(); ++block) {
            ++report.counters.page_results;
            scan_full_lossy_page(heap, block, predicate,
                                 report.counters, report.matches);
        }
        return report;
    }

    auto cursor = bitmap.pages();
    TIDBitmap::PageCursor::Page page;
    while (cursor.next(page)) {
        ++report.counters.page_results;

        if (page.lossy) {
            scan_full_lossy_page(heap, page.block, predicate,
                                 report.counters, report.matches);
            continue;
        }

        ++report.counters.exact_pages;
        if (page.recheck) {
            ++report.counters.exact_recheck_pages;
            ++report.counters.recheck_page_triggers;
        }

        const HeapPage& heap_page = heap.page(page.block);
        page.offsets->for_each([&](OffsetNumber offset) {
            ++report.counters.tuples_fetched;
            const HeapTuple& tuple =
                heap_page.tuples.at(static_cast<std::size_t>(offset - 1U));
            if (!tuple.visible) {
                return;
            }

            if (page.recheck) {
                ++report.counters.tuple_rechecks;
                if (predicate(tuple)) {
                    report.matches.push_back(TID{page.block, offset});
                    ++report.counters.emitted_tuples;
                }
            } else {
                report.matches.push_back(TID{page.block, offset});
                ++report.counters.emitted_tuples;
            }
        });
    }

    return report;
}

inline bool tid_vectors_equal(const std::vector<TID>& left,
                              const std::vector<TID>& right) {
    return left.size() == right.size() &&
           std::equal(left.begin(), left.end(), right.begin());
}

}  // namespace tbm

#endif
