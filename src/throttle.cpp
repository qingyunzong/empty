#include "vmig/throttle.hpp"

#include <algorithm>
#include <utility>

namespace vmig {

ThrottleGate::ThrottleGate(std::vector<std::chrono::nanoseconds> page_delays)
    : page_delays_(std::move(page_delays)), level_(0), interrupted_(false) {
    if (page_delays_.empty()) {
        page_delays_.push_back(std::chrono::nanoseconds::zero());
    }
}

void ThrottleGate::setLevel(int level) {
    const int max_level = static_cast<int>(page_delays_.size()) - 1;
    level_.store(std::clamp(level, 0, max_level), std::memory_order_release);
}

std::chrono::nanoseconds ThrottleGate::currentPageDelay() const {
    const int max_level = static_cast<int>(page_delays_.size()) - 1;
    const int level = std::clamp(level_.load(std::memory_order_acquire), 0, max_level);
    return page_delays_[static_cast<std::size_t>(level)];
}

void ThrottleGate::pace() {
    const auto delay = currentPageDelay();
    if (delay <= std::chrono::nanoseconds::zero()) {
        return;
    }

    std::unique_lock<std::mutex> lock(wait_mutex_);
    wait_cv_.wait_for(lock, delay, [this]() {
        return interrupted_.load(std::memory_order_acquire);
    });
}

void ThrottleGate::interrupt() {
    interrupted_.store(true, std::memory_order_release);
    wait_cv_.notify_all();
}

AutoConvergeController::AutoConvergeController(
    std::vector<std::chrono::nanoseconds> throttle_steps,
    double high_dirty_ratio,
    double low_dirty_ratio,
    int release_confirm_rounds)
    : steps_(std::move(throttle_steps)),
      high_dirty_ratio_(high_dirty_ratio),
      low_dirty_ratio_(low_dirty_ratio),
      release_confirm_rounds_(release_confirm_rounds) {
    if (steps_.empty()) {
        steps_.push_back(std::chrono::nanoseconds::zero());
    }
}

int AutoConvergeController::clampLevel(int level) const {
    const int max_level = static_cast<int>(steps_.size()) - 1;
    return std::clamp(level, 0, max_level);
}

ThrottleDecision AutoConvergeController::evaluate(
    double dirty_bytes_per_second,
    double link_bytes_per_second,
    std::chrono::nanoseconds estimated_downtime,
    std::chrono::nanoseconds max_downtime) {
    ThrottleDecision decision;
    decision.level = level_;

    const bool over_budget = estimated_downtime > max_downtime;
    const bool rate_pressure =
        link_bytes_per_second > 0.0 &&
        dirty_bytes_per_second >= link_bytes_per_second * high_dirty_ratio_;
    const bool rate_relaxed =
        link_bytes_per_second > 0.0 &&
        dirty_bytes_per_second <= link_bytes_per_second * low_dirty_ratio_;

    decision.pressure = over_budget || rate_pressure;

    if (decision.pressure) {
        triggered_ = true;
        stable_rounds_ = 0;
        const int next_level = clampLevel(level_ + 1);
        if (next_level > level_) {
            level_ = next_level;
            decision.stepped_up = true;
            decision.reason = "dirty rate or estimated downtime exceeds convergence budget";
        } else {
            decision.reason = "maximum throttle ladder step reached";
        }
        decision.level = level_;
        return decision;
    }

    if (rate_relaxed && level_ > 0) {
        ++stable_rounds_;
        if (stable_rounds_ >= release_confirm_rounds_) {
            level_ = clampLevel(level_ - 1);
            stable_rounds_ = 0;
            decision.stepped_down = true;
            decision.reason = "dirty rate stayed below release threshold";
            decision.level = level_;
        }
        return decision;
    }

    stable_rounds_ = 0;
    return decision;
}

std::chrono::nanoseconds AutoConvergeController::currentPageDelay() const {
    return steps_[static_cast<std::size_t>(clampLevel(level_))];
}

} // namespace vmig
