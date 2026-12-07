#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace ddsketch {

// Selects which end of the index range is collapsed once the bounded dense
// storage is full.
enum class FoldMode {
    // Lowest bins are merged together; high quantiles (P99/P999) stay exact.
    TowardLow,
    // Highest bins are merged together; low quantiles stay exact.
    TowardHigh,
};

// Dense contiguous integer-count storage covering at most max_bins
// consecutive bucket indices. All folding uses integer addition only, so the
// total sample count is conserved exactly with no floating-point drift.
class DenseStore {
public:
    explicit DenseStore(int max_bins = 2048,
                        FoldMode fold_mode = FoldMode::TowardLow);

    void add(int bucket_index, std::int64_t weight = 1);
    void add_zero(std::int64_t weight = 1) noexcept;
    void merge(const DenseStore& other);
    void clear() noexcept;

    std::int64_t count_at(int bucket_index) const noexcept;
    std::int64_t zero_count() const noexcept { return zero_count_; }
    std::int64_t total_count() const noexcept { return total_count_; }
    bool empty() const noexcept { return total_count_ == 0; }

    int min_index() const noexcept { return offset_; }
    int max_index() const noexcept { return offset_ + length_ - 1; }
    int max_bins() const noexcept { return max_bins_; }
    FoldMode fold_mode() const noexcept { return fold_mode_; }

    // Visits every (bucket_index, count) pair with a nonzero count in
    // ascending bucket index order.
    void for_each(const std::function<void(int, std::int64_t)>& visitor) const;

private:
    void reset_range(int new_offset, int new_length, bool fold_dropped);

    std::vector<std::int64_t> bins_;
    int max_bins_;
    int offset_ = 0;
    int length_ = 0;
    FoldMode fold_mode_;
    std::int64_t zero_count_ = 0;
    std::int64_t total_count_ = 0;
};

}  // namespace ddsketch
