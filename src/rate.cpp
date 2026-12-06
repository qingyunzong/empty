#include "vmig/rate.hpp"

#include <algorithm>
#include <thread>

namespace vmig {

EmaRateEstimator::EmaRateEstimator(double alpha) {
    reset(alpha);
}

void EmaRateEstimator::reset(double alpha) {
    alpha_ = std::clamp(alpha, 0.0, 1.0);
    smoothed_rate_bps_ = 0.0;
    has_sample_ = false;
}

void EmaRateEstimator::addSample(std::size_t bytes, std::chrono::nanoseconds elapsed) {
    if (elapsed <= std::chrono::nanoseconds::zero()) {
        return;
    }
    const double seconds = std::chrono::duration<double>(elapsed).count();
    if (seconds <= 0.0) {
        return;
    }
    addRateSample(static_cast<double>(bytes) / seconds);
}

void EmaRateEstimator::addRateSample(double bytes_per_second) {
    if (!has_sample_) {
        smoothed_rate_bps_ = bytes_per_second;
        has_sample_ = true;
        return;
    }
    smoothed_rate_bps_ += alpha_ * (bytes_per_second - smoothed_rate_bps_);
}

std::chrono::nanoseconds EmaRateEstimator::estimateTransferTime(
    std::size_t bytes, std::chrono::nanoseconds fixed_overhead) const {
    if (!has_sample_ || smoothed_rate_bps_ <= 0.0) {
        return fixed_overhead;
    }
    const double transfer_seconds =
        static_cast<double>(bytes) / smoothed_rate_bps_;
    const double total_seconds =
        transfer_seconds + std::chrono::duration<double>(fixed_overhead).count();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(total_seconds));
}

std::chrono::nanoseconds DowntimeEstimator::estimate(
    std::size_t dirty_bytes,
    double bandwidth_bytes_per_second,
    std::chrono::nanoseconds fixed_overhead) {
    if (bandwidth_bytes_per_second <= 0.0) {
        return std::chrono::nanoseconds::max();
    }
    const double transfer_seconds =
        static_cast<double>(dirty_bytes) / bandwidth_bytes_per_second;
    const double total_seconds =
        transfer_seconds + std::chrono::duration<double>(fixed_overhead).count();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(total_seconds));
}

bool DowntimeEstimator::withinBudget(
    std::size_t dirty_bytes,
    double bandwidth_bytes_per_second,
    std::chrono::nanoseconds fixed_overhead,
    std::chrono::nanoseconds max_downtime) {
    return estimate(dirty_bytes, bandwidth_bytes_per_second, fixed_overhead) <= max_downtime;
}

BandwidthLimiter::BandwidthLimiter(double bytes_per_second)
    : bytes_per_second_(bytes_per_second > 0.0 ? bytes_per_second : 0.0) {}

void BandwidthLimiter::waitForBytes(std::size_t bytes) const {
    if (bytes_per_second_ <= 0.0 || bytes == 0U) {
        return;
    }
    const double seconds = static_cast<double>(bytes) / bytes_per_second_;
    const auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(seconds));
    if (delay > std::chrono::nanoseconds::zero()) {
        std::this_thread::sleep_for(delay);
    }
}

} // namespace vmig
