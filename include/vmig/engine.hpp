#pragma once

#include "vmig/scheduler.hpp"
#include "vmig/rate.hpp"
#include "vmig/throttle.hpp"
#include "vmig/verify.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

namespace vmig {

class ConcurrentGuestWriter;

struct MigrationResult {
    bool ok = false;
    Phase phase = Phase::Idle;
    std::string error;
    MigrationStats stats;
    VerificationReport verification;
};

class MigrationEngine {
public:
    explicit MigrationEngine(MigrationConfig config);
    ~MigrationEngine();

    MigrationEngine(const MigrationEngine&) = delete;
    MigrationEngine& operator=(const MigrationEngine&) = delete;

    const MigrationConfig& config() const noexcept { return config_; }
    GuestMemory& sourceMemory() noexcept { return source_; }
    const GuestMemory& sourceMemory() const noexcept { return source_; }
    TargetMemory& targetMemory() noexcept { return target_; }
    const TargetMemory& targetMemory() const noexcept { return target_; }
    DirtyBitmapDoubleBuffer& dirtyBitmap() noexcept { return dirty_bitmap_; }
    ThrottleGate& throttleGate() noexcept { return throttle_; }
    AutoConvergeController& convergenceController() noexcept { return controller_; }

    Phase phase() const noexcept { return phase_.load(std::memory_order_acquire); }

    void requestSwitchToPostCopy() {
        switch_requested_.store(true, std::memory_order_release);
    }

    void requestCancel() {
        cancel_requested_.store(true, std::memory_order_release);
    }

    // Runs initial copy plus iterative dirty rounds and Stop-and-Copy. When a
    // Post-Copy switch is requested, it quiesces the optional writer, flushes
    // the current dirty log, and returns with Phase::PostCopy.
    MigrationResult runPreCopy(ConcurrentGuestWriter* writer = nullptr);

    PostCopyScheduler& startPostCopy(
        std::chrono::milliseconds fault_timeout = std::chrono::milliseconds{0});
    MigrationResult completePostCopy();
    MigrationResult runPostCopy();

    PostCopyScheduler* postCopyScheduler() const noexcept {
        return postcopy_scheduler_.get();
    }

private:
    struct Counters {
        std::atomic<std::uint64_t> initial_pages{0};
        std::atomic<std::uint64_t> initial_zero_pages{0};
        std::atomic<std::uint64_t> rounds{0};
        std::atomic<std::uint64_t> dirty_snapshots{0};
        std::atomic<std::uint64_t> dirty_pages_observed{0};
        std::atomic<std::uint64_t> pages_transmitted{0};
        std::atomic<std::uint64_t> zero_pages_compressed{0};
        std::atomic<std::uint64_t> logical_bytes{0};
        std::atomic<std::uint64_t> stop_copy_pages{0};
        std::atomic<std::uint64_t> switch_flush_pages{0};
        std::atomic<std::uint64_t> throttle_step_events{0};
        std::atomic<int> max_throttle_level{0};
    };

    MigrationResult buildResult(Phase phase, bool ok, std::string error,
                               std::chrono::steady_clock::time_point started,
                               const VerificationReport* verification = nullptr) const;

    void transmitFrame(const PageFrame& frame);
    MigrationResult finishStopAndCopy(
        std::vector<PageId> pending_pages,
        ConcurrentGuestWriter* writer,
        std::chrono::steady_clock::time_point started);
    MigrationResult switchToPostCopy(
        ConcurrentGuestWriter* writer,
        std::chrono::steady_clock::time_point started);
    void recordThrottleLevel(int level);
    double currentBandwidth() const;
    void mergeSchedulerStats(MigrationStats& stats) const;

    MigrationConfig config_;
    GuestMemory source_;
    TargetMemory target_;
    DirtyBitmapDoubleBuffer dirty_bitmap_;
    ThrottleGate throttle_;
    AutoConvergeController controller_;
    BandwidthLimiter limiter_;
    EmaRateEstimator link_rate_;
    EmaRateEstimator dirty_rate_;

    std::atomic<Phase> phase_;
    std::atomic<bool> switch_requested_;
    std::atomic<bool> cancel_requested_;

    Counters counters_;
    std::vector<int> throttle_history_;
    std::chrono::nanoseconds last_estimated_downtime_{0};
    std::chrono::steady_clock::time_point postcopy_started_{};

    std::unique_ptr<PostCopyScheduler> postcopy_scheduler_;
};

} // namespace vmig
