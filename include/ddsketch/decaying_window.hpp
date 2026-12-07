#pragma once

#include <cstdint>
#include <vector>

#include "ddsketch/ddsketch.hpp"

namespace ddsketch {

// Rotating ring of sub-window sketches with exponential time decay.
//
// Time is partitioned into fixed slices of `slice_seconds`. Each ring slot
// stores one DDSketch sub-window; slots are reset lazily when the ring
// reuses them. Quantile queries weight every retained bucket count by
// exp(-lambda * age_seconds) using Kahan compensated summation.
//
// Not thread-safe on its own; feed it from a single aggregation thread (for
// example by draining a ShardedDDSketch into the current slice).
class DecayingWindow {
public:
    DecayingWindow(double alpha,
                   int window_slices,
                   double slice_seconds,
                   double decay_lambda,
                   int max_bins = 2048,
                   FoldMode fold_mode = FoldMode::TowardLow,
                   double min_indexable =
                       LogMapping::kDefaultMinIndexable);

    // Rotates the ring as needed for `now_seconds` and records one sample.
    void record(double value, double now_seconds);

    // Quantile over the retained window with exponential decay weights.
    // q is clamped to [0, 1]; q == 0 and q == 1 hit the extremes directly.
    // Returns NaN when no retained samples exist.
    double quantile(double q, double now_seconds) const;

    void reset() noexcept;

    int window_slices() const noexcept {
        return static_cast<int>(sub_windows_.size());
    }
    double slice_seconds() const noexcept { return slice_seconds_; }
    double decay_lambda() const noexcept { return decay_lambda_; }
    const LogMapping& mapping() const noexcept { return mapping_; }

    // Total raw (unweighted) count currently retained in the ring.
    std::int64_t retained_count() const noexcept;

private:
    struct Slot {
        explicit Slot(const LogMapping& mapping, int max_bins,
                      FoldMode fold_mode);

        DDSketch sketch;
        long long slice = -1;
    };

    long long slice_for(double now_seconds) const noexcept;
    int slot_for(long long slice) const noexcept;
    Slot& rotate_to(double now_seconds);

    LogMapping mapping_;
    FoldMode fold_mode_;
    int max_bins_;
    double slice_seconds_;
    double decay_lambda_;
    std::vector<Slot> sub_windows_;
};

}  // namespace ddsketch
