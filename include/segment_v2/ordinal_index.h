// Segment V2 embedded indexing library — ordinal (row id -> page) index.
//
// Pages are consecutive row ranges with an associated storage offset. The
// index answers which page owns a row id and which pages intersect a row
// range, enabling late materialization: only pages holding surviving rows
// need to be decoded for projection columns.
#pragma once

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "segment_v2/row_ranges.h"

namespace segment_v2 {

struct PagePointer {
    uint64_t offset = 0;
    uint32_t num_rows = 0;
};

class OrdinalIndex {
public:
    OrdinalIndex() = default;

    // Append a page with the given storage offset and row count. Pages must
    // be appended in ordinal order.
    void append_page(uint64_t offset, uint32_t num_rows) {
        if (num_rows == 0) {
            throw std::invalid_argument("page must contain at least one row");
        }
        total_rows_ += num_rows;
        pages_.push_back(PagePointer{offset, num_rows});
    }

    uint32_t num_pages() const noexcept {
        return static_cast<uint32_t>(pages_.size());
    }

    uint32_t total_rows() const noexcept { return total_rows_; }

    const PagePointer& page(uint32_t page_id) const {
        return pages_.at(page_id);
    }

    // Return the page id that owns the given row id.
    uint32_t page_of_row(uint32_t row) const {
        if (row >= total_rows_) {
            throw std::out_of_range("row id beyond ordinal index");
        }
        uint32_t first = 0;
        uint32_t count = static_cast<uint32_t>(pages_.size());
        while (count > 0) {
            uint32_t step = count / 2;
            uint32_t mid = first + step;
            uint32_t start = page_start(mid);
            if (row >= start + pages_[mid].num_rows) {
                first = mid + 1;
                count -= step + 1;
            } else {
                count = step;
            }
        }
        return first;
    }

    // Inclusive page id span [first_page, last_page] intersecting [begin, end).
    void pages_for_span(uint32_t begin, uint32_t end,
                        uint32_t& first_page, uint32_t& last_page) const {
        if (begin >= end || end > total_rows_) {
            throw std::invalid_argument("invalid span for ordinal lookup");
        }
        first_page = page_of_row(begin);
        last_page = page_of_row(end - 1);
    }

    // Distinct page ids intersecting any range in the set.
    std::vector<uint32_t> pages_for_ranges(const RowRanges& ranges) const {
        std::vector<uint32_t> out;
        for (const RowRanges::Range& r : ranges.ranges()) {
            uint32_t first = 0;
            uint32_t last = 0;
            pages_for_span(r.begin, r.end, first, last);
            for (uint32_t p = first; p <= last; ++p) {
                if (out.empty() || out.back() != p) {
                    out.push_back(p);
                }
            }
        }
        return out;
    }

    uint32_t page_start(uint32_t page_id) const {
        uint32_t start = 0;
        for (uint32_t i = 0; i < page_id; ++i) {
            start += pages_[i].num_rows;
        }
        return start;
    }

private:
    std::vector<PagePointer> pages_;
    uint32_t total_rows_ = 0;
};

}  // namespace segment_v2
