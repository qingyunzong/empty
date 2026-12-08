#pragma once

#include <cstddef>
#include <cstdint>
#include <algorithm>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ttlstore {

using Timestamp = std::int64_t;
using Sequence = std::uint64_t;
using SegmentId = std::uint64_t;

inline constexpr Timestamp kMinTimestamp = std::numeric_limits<Timestamp>::min() / 4;
inline constexpr Timestamp kMaxTimestamp = std::numeric_limits<Timestamp>::max() / 4;
inline constexpr Sequence kMinSequence = std::numeric_limits<Sequence>::max();
inline constexpr Sequence kMaxSequence = std::numeric_limits<Sequence>::max();

struct Entry {
  std::string key;
  std::string value;
  Timestamp timestamp{0};
  Timestamp expire_at{0};
  Sequence seq{0};
};

struct SegmentStats {
  Timestamp min_timestamp{kMaxTimestamp};
  Timestamp max_timestamp{kMinTimestamp};
  Timestamp min_expire{kMaxTimestamp};
  Timestamp max_expire{kMinTimestamp};
  Sequence min_seq{kMaxSequence};
  Sequence max_seq{0};
  std::size_t entry_count{0};

  [[nodiscard]] bool empty() const noexcept { return entry_count == 0; }

  [[nodiscard]] bool fully_expired(Timestamp now) const noexcept {
    return entry_count != 0 && max_expire <= now;
  }

  [[nodiscard]] bool covers_timestamp(Timestamp ts) const noexcept {
    return entry_count != 0 && ts >= min_timestamp && ts <= max_timestamp;
  }

  void include(const Entry& entry) noexcept {
    min_timestamp = std::min(min_timestamp, entry.timestamp);
    max_timestamp = std::max(max_timestamp, entry.timestamp);
    min_expire = std::min(min_expire, entry.expire_at);
    max_expire = std::max(max_expire, entry.expire_at);
    min_seq = std::min(min_seq, entry.seq);
    max_seq = std::max(max_seq, entry.seq);
    ++entry_count;
  }

  void merge(const SegmentStats& other) noexcept {
    if (other.empty()) {
      return;
    }
    min_timestamp = std::min(min_timestamp, other.min_timestamp);
    max_timestamp = std::max(max_timestamp, other.max_timestamp);
    min_expire = std::min(min_expire, other.min_expire);
    max_expire = std::max(max_expire, other.max_expire);
    min_seq = std::min(min_seq, other.min_seq);
    max_seq = std::max(max_seq, other.max_seq);
    entry_count += other.entry_count;
  }
};

enum class SegmentClass : std::uint8_t {
  Hot = 0,
  Cold = 1,
  Tombstone = 2,
};

enum class SegmentState : std::uint8_t {
  Active = 0,
  Sealed = 1,
  Cold = 2,
  Migrating = 3,
  Tombstone = 4,
  Retired = 5,
};

struct SegmentInfo {
  SegmentId id{0};
  SegmentClass segment_class{SegmentClass::Hot};
  SegmentState state{SegmentState::Sealed};
  SegmentStats stats{};
  bool has_artifact{false};
};

struct EntryView {
  std::string key;
  std::string value;
  Timestamp timestamp{0};
  Timestamp expire_at{0};
  Sequence seq{0};
};

struct SegmentSnapshot {
  std::uint64_t generation{0};
  std::vector<SegmentInfo> segments;
  std::optional<SegmentInfo> active;
};

struct WriteResult {
  Sequence seq{0};
  SegmentId segment_id{0};
  Timestamp timestamp{0};
  Timestamp expire_at{0};
};

struct PurgeReport {
  std::size_t removed_segments{0};
  std::size_t removed_entries{0};
  std::size_t pruned_tombstones{0};
  bool changed{false};
};

struct MergeReport {
  std::size_t input_segments{0};
  std::size_t output_segments{0};
  std::size_t merged_entries{0};
  bool changed{false};
};

struct MigrateReport {
  std::size_t moved_segments{0};
  std::size_t moved_entries{0};
  bool changed{false};
};

struct MaintenanceReport {
  PurgeReport purge;
  MigrateReport migrate;
  MergeReport merge;
};

struct ScanOptions {
  std::optional<std::string> lower_key;
  std::optional<std::string> upper_key;
  std::optional<Timestamp> min_timestamp;
  std::optional<Timestamp> max_timestamp;
  std::size_t limit{0};
  bool include_cold{true};
};

}  // namespace ttlstore
