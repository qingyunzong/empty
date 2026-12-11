#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace pslot {

enum class SlotErrorCode : int {
    Success = 0,
    InvalidArgument = 1,
    SlotExhausted = 2,
    SlotNotAllocated = 3,
    SlotAlreadyAllocated = 4,
    DatabaseInUse = 5,
    CorruptMetadata = 6,
    CorruptWal = 7,
    IoError = 8,
    VersionMismatch = 9,
    SlotCountMismatch = 10,
    CheckpointFailed = 11,
};

class SlotDatabaseError : public std::runtime_error {
public:
    SlotDatabaseError(SlotErrorCode code, const std::string& message);

    SlotErrorCode code() const noexcept { return code_; }

private:
    SlotErrorCode code_;
};

const char* slot_error_name(SlotErrorCode code) noexcept;

struct Config {
    std::filesystem::path directory;

    // Number of fixed-width slots in the pool.
    std::uint64_t slot_count = 1'048'576;

    // Run a synchronous bitmap checkpoint after this many WAL records.
    // Zero disables automatic checkpointing from mutating calls.
    std::uint64_t checkpoint_every_records = 100'000;

    // When true, every WAL append is followed by fdatasync(). This gives
    // per-operation media durability but is intentionally much slower.
    bool fsync_wal_each_commit = false;

    // When positive, open() starts a background periodic checkpoint thread.
    std::chrono::milliseconds checkpoint_thread_interval{0};
};

struct RecoveryReport {
    bool checkpoint_loaded = false;
    std::uint64_t checkpoint_sequence = 0;
    std::uint64_t checkpoint_last_lsn = 0;
    std::uint64_t wal_records_scanned = 0;
    std::uint64_t wal_records_replayed = 0;
    std::uint64_t wal_records_skipped = 0;
    std::uint64_t torn_bytes_truncated = 0;
    std::uint64_t recovered_allocated = 0;
    std::uint64_t recovered_free = 0;
};

struct IntegrityReport {
    bool ok = false;
    std::uint64_t slot_count = 0;
    std::uint64_t bitmap_popcount = 0;
    std::uint64_t allocated_count = 0;
    std::uint64_t free_stack_size = 0;
    std::uint64_t expected_free = 0;
};

// Persistent fixed-size slot allocator.
//
// The implementation uses a CRC-framed append-only WAL and atomically replaced
// bitmap checkpoints. All in-memory mutation is serialized by one mutex; the
// recovery path rebuilds the free stack from the reconciled bitmap.
class SlotDatabase {
public:
    static std::unique_ptr<SlotDatabase> open(Config config);

    ~SlotDatabase();

    SlotDatabase(const SlotDatabase&) = delete;
    SlotDatabase& operator=(const SlotDatabase&) = delete;
    SlotDatabase(SlotDatabase&&) = delete;
    SlotDatabase& operator=(SlotDatabase&&) = delete;

    // Allocate one free slot. Throws SlotDatabaseError{SlotExhausted} when full.
    std::uint64_t allocate();

    // Allocate exactly count slots in one WAL record. Returns ascending IDs.
    std::vector<std::uint64_t> allocate_batch(std::uint64_t count);

    // Release one allocated slot. Releasing an unknown/free slot throws.
    void release(std::uint64_t slot);

    // Atomically validate and release a batch. Duplicate or invalid IDs cause
    // the whole batch to be rejected before any state or WAL change.
    std::size_t release_batch(std::span<const std::uint64_t> slots);

    // Write and atomically publish a bitmap checkpoint, then compact the WAL.
    void checkpoint();

    // Flush the WAL file to the operating system/media durability barrier.
    void sync_wal();

    void start_periodic_checkpoint(std::chrono::milliseconds interval);
    void stop_periodic_checkpoint();

    std::uint64_t slot_count() const noexcept;
    std::uint64_t allocated_count() const;
    std::uint64_t free_count() const;
    bool is_allocated(std::uint64_t slot) const;
    std::vector<std::uint64_t> allocated_slots() const;

    // Checks bitmap popcount, allocated counter, and exact free-stack membership.
    IntegrityReport verify_integrity() const;

    const RecoveryReport& recovery_report() const noexcept;

    // Flushes and releases filesystem resources. Intended for explicit shutdown;
    // the destructor calls it as well.
    void close();

private:
    struct CheckpointSnapshot {
        std::uint64_t sequence = 0;
        std::uint64_t last_lsn = 0;
        std::uint64_t wal_end_offset = 0;
        std::uint64_t allocated_count = 0;
        std::vector<std::uint64_t> bitmap;
    };

    SlotDatabase() = default;

    void initialize_after_open();
    std::uint64_t append_wal_record_locked(std::uint32_t type,
                                          std::span<const std::uint64_t> ids);
    void recover_from_disk();
    void load_or_create_meta();
    bool load_checkpoint();
    void replay_wal(std::uint64_t checkpoint_last_lsn);
    void rebuild_free_stack();
    void write_checkpoint_file(const CheckpointSnapshot& snapshot);
    void publish_checkpoint(CheckpointSnapshot& snapshot);
    void compact_wal_after_checkpoint(const CheckpointSnapshot& snapshot);
    bool note_mutation_and_checkpoint_locked();
    void maybe_auto_checkpoint(bool due);

    Config config_;
    int directory_fd_ = -1;
    int lock_fd_ = -1;
    int wal_fd_ = -1;

    std::uint64_t wal_bytes_ = 0;
    std::uint64_t next_lsn_ = 1;
    std::uint64_t slot_count_ = 0;
    std::uint64_t allocated_count_ = 0;
    std::uint64_t checkpoint_sequence_ = 0;
    std::uint64_t records_since_checkpoint_ = 0;

    std::vector<std::uint64_t> bitmap_;
    std::vector<std::uint64_t> free_stack_;
    std::vector<std::uint8_t> record_buffer_;

    RecoveryReport recovery_report_;

    mutable std::mutex mutex_;
    std::mutex checkpoint_mutex_;

    std::thread checkpoint_thread_;
    std::atomic<bool> checkpoint_thread_running_{false};
    std::mutex checkpoint_wait_mutex_;
    std::condition_variable checkpoint_cv_;

    bool closed_ = false;
};

} // namespace pslot
