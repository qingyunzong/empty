#pragma once

#include "vmig/types.hpp"

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <mutex>
#include <vector>

namespace vmig {

// Shared pacing gate. Writer threads call pace() after each page write; the
// active ladder delay models vCPU write throttling. The gate is interruptible
// so quiescing a workload does not wait for a full pacing interval.
class ThrottleGate {
public:
    explicit ThrottleGate(
        std::vector<std::chrono::nanoseconds> page_delays = {
            std::chrono::nanoseconds::zero()});

    void setLevel(int level);
    int level() const noexcept { return level_.load(std::memory_order_acquire); }
    std::chrono::nanoseconds currentPageDelay() const;

    void pace();
    void interrupt();

private:
    std::vector<std::chrono::nanoseconds> page_delays_;
    std::atomic<int> level_;
    std::atomic<bool> interrupted_;
    std::mutex wait_mutex_;
    std::condition_variable wait_cv_;
};

struct ThrottleDecision {
    int level = 0;
    bool stepped_up = false;
    bool stepped_down = false;
    bool pressure = false;
    std::string reason;
};

class AutoConvergeController {
public:
    AutoConvergeController(
        std::vector<std::chrono::nanoseconds> throttle_steps,
        double high_dirty_ratio = 0.85,
        double low_dirty_ratio = 0.45,
        int release_confirm_rounds = 2);

    ThrottleDecision evaluate(
        double dirty_bytes_per_second,
        double link_bytes_per_second,
        std::chrono::nanoseconds estimated_downtime,
        std::chrono::nanoseconds max_downtime);

    int level() const noexcept { return level_; }
    bool triggered() const noexcept { return triggered_; }
    std::chrono::nanoseconds currentPageDelay() const;

private:
    int clampLevel(int level) const;

    std::vector<std::chrono::nanoseconds> steps_;
    double high_dirty_ratio_;
    double low_dirty_ratio_;
    int release_confirm_rounds_;
    int level_ = 0;
    int stable_rounds_ = 0;
    bool triggered_ = false;
};

} // namespace vmig
