#pragma once

#include "ringlog/format.hpp"
#include "ringlog/storage.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace ringlog {

struct Config {
    std::filesystem::path directory;
    std::uint32_t segment_count = 4;
    std::uint64_t segment_capacity = 1ULL << 20;
    std::uint32_t max_payload = 4096;
    bool fsync_each_append = true;

    enum class ReclaimMode {
        None,
        Ring,
        Checkpoint,
    };

    ReclaimMode reclaim_mode = ReclaimMode::Checkpoint;
    bool start_reclaimer = false;
    std::chrono::milliseconds reclaim_interval = std::chrono::milliseconds{5};
};

struct AppendResult {
    std::uint64_t sequence = 0;
    std::uint64_t epoch = 0;
    std::uint32_t segment_id = 0;
    std::uint64_t offset = 0;
    std::uint32_t frame_size = 0;
};

struct Record {
    std::uint64_t sequence = 0;
    std::uint64_t epoch = 0;
    std::uint32_t segment_id = 0;
    std::uint64_t offset = 0;
    FrameType frame_type = FrameType::Data;
    std::vector<std::uint8_t> payload;
};

struct RecoveredSegment {
    std::uint32_t segment_id = 0;
    bool descriptor_valid = false;
    SegmentDescriptor descriptor{};
    std::uint64_t write_high_water = kDataStartOffset;
    std::uint64_t max_sequence = 0;
    std::uint64_t active_boundary_token = 0;
    bool active_boundary_marked = false;
    std::vector<Record> records;
};

struct RecoveryResult {
    std::vector<RecoveredSegment> segments;
    std::vector<Record> records;
    std::uint32_t active_index = 0;
    std::uint64_t next_sequence = 1;
    std::uint64_t rotation_token = 1;
};

struct ReclaimEvent {
    std::uint32_t segment_id;
    std::uint64_t old_epoch;
    std::uint64_t new_epoch;
    std::uint64_t descriptor_sequence;
};

using ReclaimCallback = std::function<void(const ReclaimEvent&)>;

class RingLog {
public:
    RingLog(Config config, StorageFactory factory);
    explicit RingLog(Config config);
    ~RingLog();

    RingLog(const RingLog&) = delete;
    RingLog& operator=(const RingLog&) = delete;

    static RecoveryResult scan(const Config& config, const StorageFactory& factory);

    AppendResult append(std::span<const std::uint8_t> payload);

    std::vector<Record> read_all() const;
    RecoveryResult recovery_snapshot() const;

    std::size_t reclaim_available();
    bool reclaim_segment(std::uint32_t segment_id);

    void start_reclaimer();
    void stop_reclaimer();
    bool reclaimer_running() const noexcept;

    void set_reclaim_watermark(std::uint64_t sequence) noexcept;
    std::uint64_t reclaim_watermark() const noexcept;

    void set_reclaim_callback(ReclaimCallback callback);

    std::uint64_t next_sequence() const noexcept;
    const Config& config() const noexcept { return config_; }

private:
    enum class SegmentState : std::uint32_t {
        Ready = 0,
        Active = 1,
        Draining = 2,
        Sealed = 3,
        Reclaiming = 4,
    };

    struct Segment {
        std::uint32_t id = 0;
        std::uint64_t capacity = 0;
        std::unique_ptr<IStorage> storage;
        std::atomic<SegmentState> state{SegmentState::Ready};
        std::atomic<std::uint64_t> epoch{1};
        std::atomic<std::uint64_t> descriptor_sequence{1};
        std::atomic<std::uint64_t> write_offset{kDataStartOffset};
        std::atomic<std::uint64_t> references{0};
        std::atomic<std::uint64_t> max_sequence{0};
        std::uint64_t recovered_high_water = kDataStartOffset;
        std::uint64_t active_boundary_token = 0;
        bool active_boundary_marked = false;
    };

    AppendResult append_on_segment(Segment& segment, std::uint64_t sequence,
                                   std::span<const std::uint8_t> payload);
    Segment* rotate_to_next(Segment& current);
    bool try_activate_ready(Segment& candidate, std::uint32_t expected_index);
    void format_segment(Segment& segment, std::uint64_t epoch,
                        std::uint64_t descriptor_sequence, std::uint64_t last_sequence);
    void publish_active_boundary(Segment& segment, std::uint64_t token);
    void write_boundary_guard(Segment& segment, std::uint64_t epoch,
                              std::uint64_t token, std::uint32_t flags);
    void reclaimer_loop();
    void initialize();
    RecoveryResult scan_segments() const;
    static RecoveryResult scan_with_factory(const Config& config,
                                            const StorageFactory& factory);

    Config config_;
    StorageFactory factory_;
    std::vector<std::unique_ptr<Segment>> segments_;
    std::atomic<std::uint32_t> active_index_{0};
    std::atomic<std::uint64_t> next_sequence_{1};
    std::atomic<std::uint64_t> rotation_token_{1};
    std::atomic<std::uint64_t> reclaim_watermark_{0};
    std::atomic<bool> stop_reclaimer_{false};
    std::thread reclaimer_thread_;
    ReclaimCallback reclaim_callback_;
    mutable std::mutex callback_mutex_;
};

} // namespace ringlog
