#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace gsb::wal {

using Clock = std::chrono::steady_clock;
using Duration = Clock::duration;

struct WalConfig {
    std::filesystem::path directory = "gsb-wal";

    // Segment size is a soft rollover threshold. A frame larger than a
    // segment is still written as one contiguous frame.
    std::uint64_t segment_max_bytes = 1ULL * 1024 * 1024;

    // Batching targets used by the load-sensitive wait controller.
    std::size_t target_batch_records = 32;
    std::size_t target_batch_bytes = 64ULL * 1024;
    std::size_t max_batch_records = 256;
    std::size_t max_batch_bytes = 1ULL * 1024 * 1024;

    // A lone submitter never pays a merge delay. Non-light bursts use an
    // adaptive window inside [min_merge_wait, max_merge_wait].
    Duration min_merge_wait = Duration::zero();
    Duration max_merge_wait = std::chrono::microseconds(120);
    std::size_t low_load_submitters = 1;
    std::size_t burst_submitters = 16;
    Duration load_window = std::chrono::milliseconds(1);

    // Disabling fsync is useful for in-memory/tmpfs benchmarking. The frame
    // anchors and recovery state machine remain fully functional.
    bool fsync_on_commit = false;
};

struct CommitOutcome {
    std::uint64_t batch_id = 0;
    std::uint64_t record_sequence = 0;
    std::size_t batch_records = 0;
    std::size_t batch_bytes = 0;
    Duration merge_wait = Duration::zero();
    Duration total_wait = Duration::zero();
};

struct WrittenBatchInfo {
    std::uint64_t batch_id = 0;
    std::uint64_t first_sequence = 0;
    std::uint64_t last_sequence = 0;
    std::size_t record_count = 0;
    std::uint64_t payload_bytes = 0;
    std::uint64_t begin_segment = 0;
    std::uint64_t end_segment = 0;
    bool crosses_segment = false;
};

struct RecoveredRecord {
    std::uint64_t sequence = 0;
    std::vector<std::byte> payload;
};

struct RecoveredBatch {
    std::uint64_t batch_id = 0;
    std::uint64_t begin_segment = 0;
    std::uint64_t end_segment = 0;
    bool crosses_segment = false;
    std::vector<RecoveredRecord> records;
};

using RecoveryCallback = std::function<void(const RecoveredBatch&)>;

struct RecoveryReport {
    std::uint64_t segments_scanned = 0;
    std::uint64_t valid_frames = 0;
    std::uint64_t valid_data_frames = 0;
    std::uint64_t recovered_records = 0;
    std::uint64_t complete_batches = 0;
    std::uint64_t cross_segment_batches = 0;
    std::uint64_t discarded_orphan_batches = 0;
    std::uint64_t discarded_corrupt_batches = 0;
    std::uint64_t orphan_frames = 0;
    std::uint64_t torn_frames = 0;
    std::uint64_t checksum_failures = 0;
    std::uint64_t truncated_segments = 0;

    std::uint64_t discarded_batches() const noexcept {
        return discarded_orphan_batches + discarded_corrupt_batches;
    }
};

struct LoadSnapshot {
    // Callers that have entered submit() but have not yet completed.
    std::size_t active_submitters = 0;
    // Records still in the coordinator queue after the current drain.
    std::size_t queued_records = 0;
    std::size_t batch_records = 0;
    std::size_t batch_bytes = 0;
    std::int64_t ema_inter_arrival_ns = -1;
    Duration elapsed_batch_age = Duration::zero();
};

struct WaitDecision {
    bool flush_now = true;
    Duration wait = Duration::zero();
    double pressure = 0.0;
    const char* reason = "immediate";
};

// Pure-ish load controller. All timing policy is deterministic for a snapshot;
// the atomic feedback fields are updated only after committed batches.
class DynamicWaitPolicy {
public:
    explicit DynamicWaitPolicy(WalConfig config = {});

    WaitDecision decide(const LoadSnapshot& snapshot) const;
    void record_batch(std::size_t records, std::size_t bytes, Duration waited);

    std::uint64_t latest_wait_ns() const noexcept;
    double smoothed_fill() const noexcept;

private:
    WalConfig config_;
    mutable std::atomic<std::int64_t> latest_wait_ns_{0};
    mutable std::atomic<double> smoothed_fill_{0.0};
};

// Low-level append-only segmented WAL with explicit BEGIN/DATA/END anchors.
// A single writer thread (or one external coordinator) may use it.
class SegmentWal {
public:
    explicit SegmentWal(WalConfig config);
    ~SegmentWal();

    SegmentWal(const SegmentWal&) = delete;
    SegmentWal& operator=(const SegmentWal&) = delete;

    void open();
    void close() noexcept;

    std::uint64_t begin_batch();
    std::uint64_t append_record(std::span<const std::byte> payload);
    void rotate_segment();
    WrittenBatchInfo commit_batch();
    void sync();

    std::uint64_t current_segment() const noexcept;
    std::uint64_t bytes_in_segment() const noexcept;

    static RecoveryReport recover(const std::filesystem::path& directory,
                                  const RecoveryCallback& replay = {});
    static std::vector<RecoveredBatch> recover_all(
        const std::filesystem::path& directory);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct KernelStats {
    std::uint64_t submissions = 0;
    std::uint64_t batches_committed = 0;
    std::uint64_t records_committed = 0;
    std::uint64_t immediate_batches = 0;
    std::uint64_t adaptive_batches = 0;
    std::uint64_t deadline_batches = 0;
    std::uint64_t early_catch_batches = 0;
    std::uint64_t max_batch_records = 0;
    std::uint64_t average_merge_wait_ns = 0;
    std::uint64_t current_dynamic_wait_ns = 0;
    std::size_t queue_depth = 0;
    double smoothed_fill = 0.0;
    bool running = false;
    bool fatal = false;
};

// Embeddable threaded group-commit kernel. submit() copies the payload, joins
// the current dynamic micro-batch, and returns after the batch anchors and
// records have been appended (and fsynced when configured).
class WalBatchKernel {
public:
    explicit WalBatchKernel(WalConfig config = {});
    ~WalBatchKernel();

    WalBatchKernel(const WalBatchKernel&) = delete;
    WalBatchKernel& operator=(const WalBatchKernel&) = delete;

    void start();
    void stop() noexcept;

    CommitOutcome submit(std::span<const std::byte> payload);
    CommitOutcome submit(const std::string& payload) {
        return submit(std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(payload.data()),
            payload.size()));
    }

    RecoveryReport recover(const RecoveryCallback& replay = {}) const;
    static RecoveryReport recover_directory(
        const std::filesystem::path& directory,
        const RecoveryCallback& replay = {});

    KernelStats stats() const;
    const WalConfig& config() const noexcept;

private:
    struct PendingRecord {
        std::vector<std::byte> payload;
        Clock::time_point enqueued;
        std::shared_ptr<std::promise<CommitOutcome>> promise;
    };

    void worker_loop();
    bool commit_group(std::vector<PendingRecord>& group,
                      std::size_t group_bytes,
                      Duration merge_wait,
                      bool immediate,
                      bool deadline_hit,
                      bool early_catch);
    void fail_queued_records(const std::exception_ptr& error);

    WalConfig config_;
    DynamicWaitPolicy policy_;
    std::unique_ptr<SegmentWal> wal_;

    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<PendingRecord> queue_;

    std::thread worker_;
    std::atomic<bool> started_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> fatal_{false};
    std::atomic<std::uint64_t> active_submitters_{0};
    std::atomic<std::int64_t> last_submit_ns_{0};
    std::atomic<std::int64_t> arrival_ema_ns_{-1};

    std::atomic<std::uint64_t> submissions_{0};
    std::atomic<std::uint64_t> batches_committed_{0};
    std::atomic<std::uint64_t> records_committed_{0};
    std::atomic<std::uint64_t> immediate_batches_{0};
    std::atomic<std::uint64_t> adaptive_batches_{0};
    std::atomic<std::uint64_t> deadline_batches_{0};
    std::atomic<std::uint64_t> early_catch_batches_{0};
    std::atomic<std::uint64_t> max_batch_records_{0};
    std::atomic<std::int64_t> total_merge_wait_ns_{0};
};

}  // namespace gsb::wal
