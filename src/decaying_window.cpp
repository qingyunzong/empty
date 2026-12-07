#include "ddsketch/decaying_window.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ddsketch {

DecayingWindow::Slot::Slot(const LogMapping& mapping, int max_bins,
                           FoldMode fold_mode)
    : sketch(mapping, max_bins, fold_mode) {}

DecayingWindow::DecayingWindow(double alpha, int window_slices,
                               double slice_seconds, double decay_lambda,
                               int max_bins, FoldMode fold_mode,
                               double min_indexable)
    : mapping_(alpha, min_indexable),
      fold_mode_(fold_mode),
      max_bins_(max_bins),
      slice_seconds_(slice_seconds),
      decay_lambda_(decay_lambda) {
    if (window_slices <= 0) {
        throw std::invalid_argument("window_slices must be positive");
    }
    if (!(slice_seconds > 0.0)) {
        throw std::invalid_argument("slice_seconds must be positive");
    }
    if (decay_lambda < 0.0) {
        throw std::invalid_argument("decay_lambda must be non-negative");
    }
    sub_windows_.reserve(static_cast<std::size_t>(window_slices));
    for (int i = 0; i < window_slices; ++i) {
        sub_windows_.emplace_back(mapping_, max_bins_, fold_mode_);
    }
}

long long DecayingWindow::slice_for(double now_seconds) const noexcept {
    return static_cast<long long>(std::floor(now_seconds / slice_seconds_));
}

int DecayingWindow::slot_for(long long slice) const noexcept {
    const long long capacity =
        static_cast<long long>(sub_windows_.size());
    long long index = slice % capacity;
    if (index < 0) {
        index += capacity;
    }
    return static_cast<int>(index);
}

DecayingWindow::Slot& DecayingWindow::rotate_to(double now_seconds) {
    const long long slice = slice_for(now_seconds);
    const int position = slot_for(slice);
    Slot& slot = sub_windows_[static_cast<std::size_t>(position)];
    if (slot.slice != slice) {
        // A reused position is either fresh or already outside the window;
        // either way its previous contents must not contribute.
        slot.sketch.clear();
        slot.slice = slice;
    }
    return slot;
}

void DecayingWindow::record(double value, double now_seconds) {
    if (std::isnan(now_seconds)) {
        throw std::invalid_argument("timestamp must not be NaN");
    }
    rotate_to(now_seconds).sketch.record(value);
}

std::int64_t DecayingWindow::retained_count() const noexcept {
    std::int64_t total = 0;
    long long newest = -1;
    for (const Slot& slot : sub_windows_) {
        newest = std::max(newest, slot.slice);
    }
    const long long capacity =
        static_cast<long long>(sub_windows_.size());
    for (const Slot& slot : sub_windows_) {
        if (slot.slice >= 0 && newest - slot.slice < capacity) {
            total += slot.sketch.total_count();
        }
    }
    return total;
}

void DecayingWindow::reset() noexcept {
    for (Slot& slot : sub_windows_) {
        slot.sketch.clear();
        slot.slice = -1;
    }
}

double DecayingWindow::quantile(double q, double now_seconds) const {
    if (std::isnan(now_seconds)) {
        throw std::invalid_argument("timestamp must not be NaN");
    }
    q = std::clamp(q, 0.0, 1.0);

    struct WeightedBin {
        int index;
        double weight;
    };
    std::vector<WeightedBin> weighted;
    double zero_weight = 0.0;
    double zero_compensation = 0.0;
    double total_weight = 0.0;
    double total_compensation = 0.0;

    const long long current_slice = slice_for(now_seconds);
    const int capacity = static_cast<int>(sub_windows_.size());

    for (const Slot& slot : sub_windows_) {
        if (slot.slice < 0 || slot.sketch.empty() ||
            current_slice - slot.slice >= capacity) {
            continue;
        }
        const double age =
            (current_slice - slot.slice) * slice_seconds_;
        const double weight = std::exp(-decay_lambda_ * age);
        if (weight <= 0.0) {
            continue;
        }

        const auto add_weight = [](double& sum, double& compensation,
                                   double increment) {
            const double adjusted = increment - compensation;
            const double next = sum + adjusted;
            compensation = (next - sum) - adjusted;
            sum = next;
        };

        if (slot.sketch.zero_count() > 0) {
            add_weight(zero_weight, zero_compensation,
                       weight * static_cast<double>(slot.sketch.zero_count()));
        }

        slot.sketch.store().for_each(
            [&](int bucket_index, std::int64_t count) {
                weighted.push_back(
                    {bucket_index,
                     weight * static_cast<double>(count)});
                add_weight(total_weight, total_compensation,
                           weight * static_cast<double>(count));
            });
    }

    const double zero_total = zero_weight;
    const double grand_total = total_weight + zero_total;
    if (grand_total <= 0.0) {
        return std::numeric_limits<double>::quiet_NaN();
    }

    if (q == 0.0) {
        if (zero_total > 0.0) {
            return 0.0;
        }
        auto it = std::min_element(
            weighted.begin(), weighted.end(),
            [](const WeightedBin& a, const WeightedBin& b) {
                return a.index < b.index;
            });
        return mapping_.value(it->index);
    }

    std::sort(weighted.begin(), weighted.end(),
              [](const WeightedBin& a, const WeightedBin& b) {
                  return a.index < b.index;
              });

    std::vector<WeightedBin> merged;
    merged.reserve(weighted.size());
    for (const WeightedBin& bin : weighted) {
        if (!merged.empty() && merged.back().index == bin.index) {
            merged.back().weight += bin.weight;
        } else {
            merged.push_back(bin);
        }
    }

    double target = q * grand_total;
    if (q == 1.0) {
        target = grand_total;
    }

    double cumulative = zero_total;
    if (target <= cumulative) {
        return 0.0;
    }
    for (const WeightedBin& bin : merged) {
        cumulative += bin.weight;
        if (target <= cumulative) {
            return mapping_.value(bin.index);
        }
    }
    return mapping_.value(merged.back().index);
}

}  // namespace ddsketch
