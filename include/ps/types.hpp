#pragma once

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ps {

using Seq = std::uint64_t;
using Key = std::uint64_t;
using Byte = std::uint8_t;

inline constexpr Seq kInvalidSeq = 0;
inline constexpr std::uint32_t kDefaultMaxValueSize = 16U * 1024U * 1024U;

class PsError : public std::runtime_error {
public:
    explicit PsError(const std::string& message) : std::runtime_error(message) {}
};

class CorruptionError : public PsError {
public:
    explicit CorruptionError(const std::string& message) : PsError(message) {}
};

class PowerLossSimulated : public PsError {
public:
    explicit PowerLossSimulated(const std::string& message) : PsError(message) {}
};

enum class WalOperation : std::uint16_t {
    Put = 1,
    Delete = 2,
};

enum class CheckpointStage {
    SnapshotHeaderWritten,
    SnapshotEntriesWritten,
    SnapshotTempSynced,
    SnapshotRenamed,
    ManifestTempWritten,
    ManifestRenamed,
};

// Test-only crash seams. Production code leaves every hook empty.
struct FaultHooks {
    // Return a prefix length to write for a WAL frame, then the kernel injects
    // PowerLossSimulated after that partial write.
    std::function<std::optional<std::size_t>(Seq sequence, std::size_t frame_size)>
        wal_partial_prefix;

    // Throwing from this hook models power loss at a durable checkpoint stage.
    std::function<void(CheckpointStage stage)> checkpoint_stage;
};

struct Config {
    std::filesystem::path directory = "ps-data";

    // fsync every committed WAL frame and every finished snapshot/manifest.
    // Keep this true for crash-certified deployments. Benchmarks may disable
    // per-commit fsync while still exercising the same file format/recovery.
    bool wal_fsync = true;
    bool artifact_fsync = true;

    // After a checkpoint manifest is durable, delete WAL segments whose whole
    // sequence range is covered by the anchored snapshot.
    bool garbage_collect_wal_segments = true;

    std::uint32_t max_value_size = kDefaultMaxValueSize;

    FaultHooks faults;
};

struct Entry {
    Key key = 0;
    Seq version_seq = 0;
    std::string value;
};

struct RecoveryReport {
    bool used_snapshot = false;
    Seq snapshot_anchor = 0;
    std::uint64_t snapshot_entries = 0;
    std::uint64_t snapshot_bytes = 0;

    std::uint64_t wal_records_replayed = 0;
    std::uint64_t wal_bytes_scanned = 0;
    std::uint64_t incomplete_bytes_removed = 0;
    std::uint64_t temporary_artifacts_removed = 0;
    std::uint64_t wal_segments_removed = 0;
    std::uint64_t invalid_snapshots_removed = 0;

    std::chrono::nanoseconds elapsed{0};

    [[nodiscard]] double recovery_milliseconds() const {
        return std::chrono::duration<double, std::milli>(elapsed).count();
    }
};

struct CheckpointReport {
    Seq anchor_sequence = 0;
    std::uint64_t live_entries = 0;
    std::uint64_t snapshot_bytes = 0;
    std::uint64_t anchor_wal_segment = 0;
    std::uint64_t anchor_wal_offset = 0;
    std::uint64_t wal_segments_removed = 0;
    std::chrono::nanoseconds elapsed{0};

    [[nodiscard]] double checkpoint_milliseconds() const {
        return std::chrono::duration<double, std::milli>(elapsed).count();
    }
};

struct StoreStats {
    Seq next_sequence = 1;
    std::uint64_t live_keys = 0;
    std::uint64_t committed_operations = 0;
    RecoveryReport recovery;
    CheckpointReport last_checkpoint;
};

std::string temporary_directory();

} // namespace ps
