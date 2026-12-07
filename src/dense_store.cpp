#include "ddsketch/dense_store.hpp"

#include <algorithm>
#include <stdexcept>

namespace ddsketch {

DenseStore::DenseStore(int max_bins, FoldMode fold_mode)
    : bins_(static_cast<std::size_t>(max_bins), 0),
      max_bins_(max_bins),
      fold_mode_(fold_mode) {
    if (max_bins <= 0) {
        throw std::invalid_argument("max_bins must be positive");
    }
}

void DenseStore::reset_range(int new_offset, int new_length,
                             bool fold_dropped) {
    if (new_length <= 0) {
        offset_ = new_offset;
        length_ = 0;
        return;
    }

    if (length_ == 0) {
        offset_ = new_offset;
        length_ = new_length;
        std::fill_n(bins_.begin(), max_bins_, 0);
        return;
    }

    const int old_offset = offset_;
    const int old_length = length_;
    std::vector<std::int64_t> old(bins_.begin(),
                                  bins_.begin() + old_length);
    std::fill_n(bins_.begin(), max_bins_, 0);

    const int overlap_begin = std::max(old_offset, new_offset);
    const int overlap_end =
        std::min(old_offset + old_length, new_offset + new_length);
    for (int idx = overlap_begin; idx < overlap_end; ++idx) {
        bins_[static_cast<std::size_t>(idx - new_offset)] =
            old[static_cast<std::size_t>(idx - old_offset)];
    }

    if (fold_dropped) {
        std::int64_t dropped_low = 0;
        const int low_end =
            std::min(overlap_begin, old_offset + old_length);
        for (int idx = old_offset; idx < low_end; ++idx) {
            dropped_low += old[static_cast<std::size_t>(idx - old_offset)];
        }
        std::int64_t dropped_high = 0;
        const int high_begin = std::max(overlap_end, old_offset);
        for (int idx = high_begin; idx < old_offset + old_length; ++idx) {
            dropped_high += old[static_cast<std::size_t>(idx - old_offset)];
        }
        bins_[0] += dropped_low;
        bins_[static_cast<std::size_t>(new_length - 1)] += dropped_high;
    }

    offset_ = new_offset;
    length_ = new_length;
}

void DenseStore::add(int bucket_index, std::int64_t weight) {
    if (weight <= 0) {
        throw std::invalid_argument("weight must be positive");
    }

    if (length_ == 0) {
        offset_ = bucket_index;
        length_ = 1;
        bins_[0] = weight;
        total_count_ += weight;
        return;
    }

    if (bucket_index >= offset_ && bucket_index < offset_ + length_) {
        bins_[static_cast<std::size_t>(bucket_index - offset_)] += weight;
        total_count_ += weight;
        return;
    }

    int target_offset = offset_;
    int target_length = length_;
    bool full_fold = false;
    int absorb_index = bucket_index;

    if (bucket_index > max_index()) {
        const int span = bucket_index - offset_ + 1;
        if (span <= max_bins_) {
            target_length = span;
        } else if (fold_mode_ == FoldMode::TowardLow) {
            target_offset = bucket_index - max_bins_ + 1;
            target_length = max_bins_;
            full_fold = true;
        } else {
            absorb_index = max_index();
        }
    } else {
        const int span = (offset_ + length_ - 1) - bucket_index + 1;
        if (span <= max_bins_) {
            target_offset = bucket_index;
            target_length = span;
        } else if (fold_mode_ == FoldMode::TowardHigh) {
            target_offset = bucket_index;
            target_length = max_bins_;
            full_fold = true;
        } else {
            absorb_index = min_index();
        }
    }

    if (target_offset != offset_ || target_length != length_) {
        reset_range(target_offset, target_length, full_fold);
    }
    bins_[static_cast<std::size_t>(absorb_index - offset_)] += weight;
    total_count_ += weight;
}

void DenseStore::add_zero(std::int64_t weight) noexcept {
    zero_count_ += weight;
    total_count_ += weight;
}

void DenseStore::merge(const DenseStore& other) {
    if (other.zero_count_ > 0) {
        add_zero(other.zero_count_);
    }
    other.for_each([this](int idx, std::int64_t count) { add(idx, count); });
}

void DenseStore::clear() noexcept {
    offset_ = 0;
    length_ = 0;
    zero_count_ = 0;
    total_count_ = 0;
    std::fill(bins_.begin(), bins_.end(), 0);
}

std::int64_t DenseStore::count_at(int bucket_index) const noexcept {
    if (length_ == 0 || bucket_index < offset_ ||
        bucket_index >= offset_ + length_) {
        return 0;
    }
    return bins_[static_cast<std::size_t>(bucket_index - offset_)];
}

void DenseStore::for_each(
    const std::function<void(int, std::int64_t)>& visitor) const {
    for (int pos = 0; pos < length_; ++pos) {
        const std::int64_t count = bins_[static_cast<std::size_t>(pos)];
        if (count > 0) {
            visitor(offset_ + pos, count);
        }
    }
}

}  // namespace ddsketch
