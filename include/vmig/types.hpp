#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vmig {

using PageId = std::uint32_t;

inline constexpr std::size_t kDefaultPageSize = 4096;
inline constexpr std::size_t kSha256DigestSize = 32;

enum class Phase : std::uint8_t {
    Idle = 0,
    InitialCopy,
    PreCopyRound,
    StopAndCopy,
    PostCopy,
    Completed,
    Failed,
    Cancelled
};

const char* phaseName(Phase phase);

struct MigrationConfig {
    std::size_t page_size = kDefaultPageSize;
    std::size_t page_count = 0;

    // Simulated wire bandwidth used by the in-process frame shaper. The EMA
    // estimator separately measures the throughput actually observed.
    double initial_bandwidth_bytes_per_second = 64.0 * 1024.0 * 1024.0;
    double ema_alpha = 0.35;

    std::chrono::nanoseconds max_downtime{std::chrono::milliseconds{10}};
    std::chrono::nanoseconds stop_copy_overhead{std::chrono::milliseconds{1}};
    std::size_t max_precopy_rounds = 64;

    bool auto_converge = true;

    // Per-writer-page pacing delays. Index zero is unthrottled. The controller
    // advances one ladder step per non-converged Pre-Copy round.
    std::vector<std::chrono::nanoseconds> throttle_page_delays = {
        std::chrono::nanoseconds::zero(),
        std::chrono::microseconds{500},
        std::chrono::milliseconds{2},
        std::chrono::milliseconds{10},
        std::chrono::milliseconds{30},
        std::chrono::milliseconds{80}
    };

    std::chrono::milliseconds fault_timeout{5000};
    std::chrono::milliseconds postcopy_completion_timeout{30000};
    std::chrono::nanoseconds postcopy_page_delay{0};

    // Test/integration hook: request a Post-Copy switch after this many pages
    // have completed the initial sequential scan. Zero disables the hook.
    std::size_t switch_after_initial_pages = 0;
};

struct MigrationStats {
    Phase final_phase = Phase::Idle;

    std::uint64_t initial_pages_sent = 0;
    std::uint64_t initial_zero_pages = 0;
    std::uint64_t precopy_rounds = 0;
    std::uint64_t dirty_snapshots = 0;
    std::uint64_t dirty_pages_observed = 0;

    std::uint64_t pages_transmitted = 0;
    std::uint64_t zero_pages_compressed = 0;
    std::uint64_t logical_bytes_transmitted = 0;
    std::uint64_t stop_copy_pages = 0;
    std::uint64_t switch_flush_pages = 0;

    bool auto_converge_triggered = false;
    std::uint64_t throttle_step_events = 0;
    int max_throttle_level = 0;
    std::vector<int> throttle_level_history;

    double measured_link_bytes_per_second = 0.0;
    double measured_dirty_bytes_per_second = 0.0;
    std::chrono::nanoseconds estimated_final_downtime{0};

    std::uint64_t postcopy_high_requests = 0;
    std::uint64_t postcopy_duplicate_requests = 0;
    std::uint64_t postcopy_high_pages = 0;
    std::uint64_t postcopy_background_pages = 0;
    std::uint64_t postcopy_late_background_discarded = 0;
    std::uint64_t postcopy_fault_timeouts = 0;

    std::chrono::nanoseconds elapsed{0};
};

} // namespace vmig
