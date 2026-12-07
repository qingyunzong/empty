#include "ddsketch/ddsketch.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace ddsketch {

DDSketch::DDSketch(double alpha, int max_bins, FoldMode fold_mode,
                   double min_indexable)
    : mapping_(alpha, min_indexable),
      store_(max_bins, fold_mode) {}

DDSketch::DDSketch(const LogMapping& mapping, int max_bins,
                   FoldMode fold_mode)
    : mapping_(mapping),
      store_(max_bins, fold_mode) {}

void DDSketch::record(double value) {
    if (std::isnan(value)) {
        throw std::invalid_argument("NaN samples are not supported");
    }
    if (value < 0.0) {
        value = -value;
    }
    if (!mapping_.is_indexable(value)) {
        store_.add_zero();
        return;
    }
    store_.add(mapping_.index(value));
}

double DDSketch::quantile(double q) const {
    if (empty()) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    q = std::clamp(q, 0.0, 1.0);

    const std::int64_t total = store_.total_count();
    std::int64_t target = static_cast<std::int64_t>(q * total);
    if (q == 1.0) {
        target = total - 1;
    }

    std::int64_t cumulative = store_.zero_count();
    if (target < cumulative) {
        return 0.0;
    }

    double answer = 0.0;
    store_.for_each([&](int bucket_index, std::int64_t count) {
        cumulative += count;
        if (answer == 0.0 && target < cumulative) {
            answer = mapping_.value(bucket_index);
        }
    });
    if (answer == 0.0) {
        answer = mapping_.value(store_.max_index());
    }
    return answer;
}

void DDSketch::merge(const DDSketch& other) {
    if (!mapping_.compatible_with(other.mapping_)) {
        throw std::invalid_argument(
            "cannot merge sketches with different alpha or zero threshold");
    }
    if (store_.fold_mode() != other.store_.fold_mode()) {
        throw std::invalid_argument(
            "cannot merge sketches with different fold modes");
    }
    store_.merge(other.store_);
}

void DDSketch::clear() {
    store_.clear();
}

}  // namespace ddsketch
