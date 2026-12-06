#pragma once

#include "bcache/types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace bcache {

struct PiWritebackConfig {
    double target_percent = 10.0;
    double capacity_bytes = 64.0 * 1024.0 * 1024.0;
    double proportional_gain_per_second = 0.05;
    double integral_gain_per_second_squared = 0.01;
    double min_rate_bytes_per_second = 0.0;
    double max_rate_bytes_per_second = 8.0 * 1024.0 * 1024.0;
    double sample_period_seconds = 0.1;
};

class WritebackPiController {
public:
    explicit WritebackPiController(PiWritebackConfig config = {})
        : config_(config),
          target_bytes_(config.capacity_bytes * config.target_percent / 100.0) {
        if (!std::isfinite(config_.target_percent) || config_.target_percent < 0.0 ||
            config_.target_percent > 100.0) {
            throw BcacheError("writeback_percent must be in [0, 100]");
        }
        if (!std::isfinite(config_.capacity_bytes) || config_.capacity_bytes <= 0.0) {
            throw BcacheError("PI capacity must be positive");
        }
        if (!std::isfinite(config_.proportional_gain_per_second) ||
            config_.proportional_gain_per_second < 0.0 ||
            !std::isfinite(config_.integral_gain_per_second_squared) ||
            config_.integral_gain_per_second_squared < 0.0) {
            throw BcacheError("PI gains must be non-negative and finite");
        }
        if (!std::isfinite(config_.min_rate_bytes_per_second) ||
            !std::isfinite(config_.max_rate_bytes_per_second) ||
            config_.min_rate_bytes_per_second < 0.0 ||
            config_.max_rate_bytes_per_second < config_.min_rate_bytes_per_second) {
            throw BcacheError("PI rate limits are invalid");
        }
        if (!std::isfinite(config_.sample_period_seconds) ||
            config_.sample_period_seconds <= 0.0) {
            throw BcacheError("PI sample period must be positive");
        }
    }

    double target_bytes() const noexcept {
        return target_bytes_;
    }

    double rate_bytes_per_second() const noexcept {
        return rate_bps_;
    }

    uint64_t cycle_budget_bytes() const noexcept {
        return cycle_budget_bytes_;
    }

    uint64_t sample_count() const noexcept {
        return sample_count_;
    }

    double integral_term() const noexcept {
        return integral_output_;
    }

    double update(uint64_t dirty_bytes, double elapsed_seconds) {
        if (!std::isfinite(elapsed_seconds) || elapsed_seconds <= 0.0) {
            throw BcacheError("PI elapsed time must be positive");
        }

        const double error_bytes = static_cast<double>(dirty_bytes) - target_bytes_;
        const double proportional = config_.proportional_gain_per_second * error_bytes;
        integral_output_ += config_.integral_gain_per_second_squared * error_bytes * elapsed_seconds;

        const double integral_lower = config_.min_rate_bytes_per_second - proportional;
        const double integral_upper = config_.max_rate_bytes_per_second - proportional;
        integral_output_ = std::clamp(integral_output_, integral_lower, integral_upper);

        const double raw_rate = proportional + integral_output_;
        rate_bps_ = std::clamp(
            raw_rate,
            config_.min_rate_bytes_per_second,
            config_.max_rate_bytes_per_second);

        const double budget = rate_bps_ * elapsed_seconds;
        const double rounded_budget = std::floor(budget + 0.5);
        if (rounded_budget <= 0.0) {
            cycle_budget_bytes_ = 0;
        } else if (rounded_budget >= static_cast<double>(std::numeric_limits<uint64_t>::max())) {
            cycle_budget_bytes_ = std::numeric_limits<uint64_t>::max();
        } else {
            cycle_budget_bytes_ = static_cast<uint64_t>(rounded_budget);
        }
        ++sample_count_;
        return rate_bps_;
    }

    double update(uint64_t dirty_bytes) {
        return update(dirty_bytes, config_.sample_period_seconds);
    }

    void reset() noexcept {
        integral_output_ = 0.0;
        rate_bps_ = 0.0;
        cycle_budget_bytes_ = 0;
        sample_count_ = 0;
    }

private:
    PiWritebackConfig config_;
    double target_bytes_;
    double integral_output_ = 0.0;
    double rate_bps_ = 0.0;
    uint64_t cycle_budget_bytes_ = 0;
    uint64_t sample_count_ = 0;
};

} // namespace bcache
