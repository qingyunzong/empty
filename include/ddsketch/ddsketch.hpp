#pragma once

#include <cstdint>

#include "ddsketch/dense_store.hpp"
#include "ddsketch/log_mapping.hpp"

namespace ddsketch {

// A single-threaded DDSketch: logarithmic bucket mapping over a bounded
// dense store with an independent zero bucket for sub-threshold samples.
class DDSketch {
public:
    explicit DDSketch(double alpha,
                      int max_bins = 2048,
                      FoldMode fold_mode = FoldMode::TowardLow,
                      double min_indexable =
                          LogMapping::kDefaultMinIndexable);

    // Convenience constructor reusing an existing (shared) mapping.
    DDSketch(const LogMapping& mapping,
             int max_bins = 2048,
             FoldMode fold_mode = FoldMode::TowardLow);

    // Records one sample. Negative values use their absolute magnitude;
    // NaN is rejected. Zero and sub-threshold values hit the zero bucket.
    void record(double value);

    // Nearest-rank quantile, q is clamped to [0, 1]. Returns NaN when empty.
    // The returned representative has relative error at most alpha for every
    // indexable sample rank.
    double quantile(double q) const;

    // Lossless merge of equally precise sketches. Throws std::invalid_argument
    // when alpha or the zero threshold differ, or fold modes differ.
    void merge(const DDSketch& other);

    void clear();

    const LogMapping& mapping() const noexcept { return mapping_; }
    const DenseStore& store() const noexcept { return store_; }

    std::int64_t total_count() const noexcept { return store_.total_count(); }
    std::int64_t zero_count() const noexcept { return store_.zero_count(); }
    bool empty() const noexcept { return store_.empty(); }

    int max_bins() const noexcept { return store_.max_bins(); }
    FoldMode fold_mode() const noexcept { return store_.fold_mode(); }

private:
    LogMapping mapping_;
    DenseStore store_;
};

}  // namespace ddsketch
