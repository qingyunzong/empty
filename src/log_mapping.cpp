#include "ddsketch/log_mapping.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace ddsketch {

LogMapping::LogMapping(double alpha, double min_indexable)
    : alpha_(alpha),
      gamma_((1.0 + alpha) / (1.0 - alpha)),
      log_gamma_(0.0),
      min_indexable_(min_indexable) {
    if (!(alpha > 0.0) || !(alpha < 1.0)) {
        throw std::invalid_argument("alpha must satisfy 0 < alpha < 1");
    }
    if (!(min_indexable > 0.0) ||
        !std::isfinite(min_indexable) ||
        min_indexable < std::numeric_limits<double>::min()) {
        throw std::invalid_argument(
            "min_indexable must be a positive normal double");
    }
    log_gamma_ = std::log(gamma_);

    const double min_finite = std::numeric_limits<double>::min();
    const double max_finite = std::numeric_limits<double>::max();
    min_index_ = static_cast<int>(
        std::ceil(std::log(min_finite) / log_gamma_));
    max_index_ = static_cast<int>(
        std::floor(std::log(max_finite) / log_gamma_));
    if (max_index_ - min_index_ > std::numeric_limits<int>::max() / 2) {
        throw std::invalid_argument(
            "alpha is too small: indexable bucket span exceeds int range");
    }
}

bool LogMapping::is_indexable(double value) const noexcept {
    if (value < 0.0) {
        value = -value;
    }
    return value >= min_indexable_ && std::isfinite(value);
}

int LogMapping::index(double value) const {
    if (value < 0.0) {
        value = -value;
    }
    if (value < min_indexable_ || !std::isfinite(value)) {
        throw std::invalid_argument("value is not indexable");
    }
    long long raw = static_cast<long long>(
        std::ceil(std::log(value) / log_gamma_ - 1e-12));
    if (raw < min_index_) {
        raw = min_index_;
    } else if (raw > max_index_) {
        raw = max_index_;
    }
    return static_cast<int>(raw);
}

double LogMapping::value(int bucket_index) const {
    return 2.0 * std::exp(static_cast<double>(bucket_index) * log_gamma_) /
           (gamma_ + 1.0);
}

bool LogMapping::compatible_with(const LogMapping& other) const noexcept {
    const double eps = 1e-12;
    const double alpha_scale =
        std::max(std::fabs(alpha_), std::fabs(other.alpha_));
    const double min_scale =
        std::max(std::fabs(min_indexable_),
                 std::fabs(other.min_indexable_));
    return std::fabs(alpha_ - other.alpha_) <= eps * alpha_scale &&
           std::fabs(min_indexable_ - other.min_indexable_) <=
               eps * min_scale;
}

}  // namespace ddsketch
