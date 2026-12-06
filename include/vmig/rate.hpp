#pragma once

#include <chrono>
#include <cstddef>

namespace vmig {

class EmaRateEstimator {
public:
    explicit EmaRateEstimator(double alpha = 0.35);

    void reset(double alpha = 0.35);
    void addSample(std::size_t bytes, std::chrono::nanoseconds elapsed);
    void addRateSample(double bytes_per_second);

    double rateBytesPerSecond() const noexcept { return smoothed_rate_bps_; }
    bool hasSample() const noexcept { return has_sample_; }

    std::chrono::nanoseconds estimateTransferTime(
        std::size_t bytes,
        std::chrono::nanoseconds fixed_overhead = std::chrono::nanoseconds::zero()) const;

private:
    double alpha_;
    double smoothed_rate_bps_ = 0.0;
    bool has_sample_ = false;
};

class DowntimeEstimator {
public:
    static std::chrono::nanoseconds estimate(
        std::size_t dirty_bytes,
        double bandwidth_bytes_per_second,
        std::chrono::nanoseconds fixed_overhead);

    static bool withinBudget(
        std::size_t dirty_bytes,
        double bandwidth_bytes_per_second,
        std::chrono::nanoseconds fixed_overhead,
        std::chrono::nanoseconds max_downtime);
};

// Simple deterministic-shaped limiter. It deliberately models a link with a
// configured nominal rate; the EMA estimator measures the resulting elapsed
// transfer rate for the control decision.
class BandwidthLimiter {
public:
    explicit BandwidthLimiter(double bytes_per_second);

    void waitForBytes(std::size_t bytes) const;
    double bytesPerSecond() const noexcept { return bytes_per_second_; }

private:
    double bytes_per_second_;
};

} // namespace vmig
