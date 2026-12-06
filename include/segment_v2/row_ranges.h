// Segment V2 embedded indexing library — sorted disjoint half-open row ranges.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace segment_v2 {

// Normalized collection of half-open intervals [begin, end) over row ids.
// Invariant: sorted, non-empty, mutually disjoint and non-adjacent (adjacent
// intervals are merged), end <= num_rows.
class RowRanges {
public:
    struct Range {
        uint32_t begin = 0;
        uint32_t end = 0;

        Range() = default;
        Range(uint32_t b, uint32_t e) : begin(b), end(e) {}

        bool empty() const noexcept { return begin >= end; }
        uint32_t size() const noexcept { return end - begin; }
        bool contains(uint32_t row) const noexcept {
            return begin <= row && row < end;
        }
    };

    RowRanges() = default;

    explicit RowRanges(std::vector<Range> raw) {
        std::sort(raw.begin(), raw.end(), [](const Range& a, const Range& b) {
            return a.begin < b.begin;
        });
        for (const Range& r : raw) {
            if (r.empty()) {
                continue;
            }
            if (!ranges_.empty() && r.begin <= ranges_.back().end) {
                if (r.end > ranges_.back().end) {
                    ranges_.back().end = r.end;
                }
            } else {
                ranges_.push_back(r);
            }
        }
    }

    static RowRanges all(uint32_t num_rows) {
        RowRanges r;
        if (num_rows > 0) {
            r.ranges_.push_back(Range(0, num_rows));
        }
        return r;
    }

    static RowRanges none() {
        return RowRanges();
    }

    static RowRanges single(uint32_t begin, uint32_t end) {
        std::vector<Range> v;
        if (begin < end) {
            v.push_back(Range(begin, end));
        }
        return RowRanges(std::move(v));
    }

    bool empty() const noexcept { return ranges_.empty(); }

    const std::vector<Range>& ranges() const noexcept { return ranges_; }

    uint64_t row_count() const noexcept {
        uint64_t total = 0;
        for (const Range& r : ranges_) {
            total += r.size();
        }
        return total;
    }

    bool contains(uint32_t row) const noexcept {
        auto it = std::upper_bound(
            ranges_.begin(), ranges_.end(), row,
            [](uint32_t value, const Range& r) { return value < r.begin; });
        if (it == ranges_.begin()) {
            return false;
        }
        --it;
        return it->contains(row);
    }

    // OR: union of two normalized range sets.
    RowRanges union_with(const RowRanges& other) const {
        std::vector<Range> merged;
        merged.reserve(ranges_.size() + other.ranges_.size());
        merged.insert(merged.end(), ranges_.begin(), ranges_.end());
        merged.insert(merged.end(), other.ranges_.begin(), other.ranges_.end());
        return RowRanges(std::move(merged));
    }

    // AND: intersection of two normalized range sets.
    RowRanges intersect_with(const RowRanges& other) const {
        std::vector<Range> out;
        size_t i = 0;
        size_t j = 0;
        while (i < ranges_.size() && j < other.ranges_.size()) {
            const Range& a = ranges_[i];
            const Range& b = other.ranges_[j];
            uint32_t lo = std::max(a.begin, b.begin);
            uint32_t hi = std::min(a.end, b.end);
            if (lo < hi) {
                if (!out.empty() && lo <= out.back().end) {
                    if (hi > out.back().end) {
                        out.back().end = hi;
                    }
                } else {
                    out.push_back(Range(lo, hi));
                }
            }
            if (a.end < b.end) {
                ++i;
            } else if (b.end < a.end) {
                ++j;
            } else {
                ++i;
                ++j;
            }
        }
        RowRanges r;
        r.ranges_ = std::move(out);
        return r;
    }

    std::vector<uint32_t> to_rows() const {
        std::vector<uint32_t> rows;
        rows.reserve(static_cast<size_t>(row_count()));
        for (const Range& r : ranges_) {
            for (uint32_t row = r.begin; row < r.end; ++row) {
                rows.push_back(row);
            }
        }
        return rows;
    }

private:
    std::vector<Range> ranges_;
};

}  // namespace segment_v2
