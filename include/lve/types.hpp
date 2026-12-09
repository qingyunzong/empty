#pragma once

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace lve {

using Key = std::uint64_t;
using RecordId = std::uint64_t;
using SegmentId = std::uint64_t;
using MigrationId = std::uint64_t;

class LveError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

struct ValueLocation {
  SegmentId segment_id = 0;
  std::uint64_t offset = 0;
  std::uint64_t length = 0;
  std::uint32_t crc32 = 0;
  RecordId record_id = 0;
  std::uint64_t version = 1;
};

struct ScannedRecord {
  RecordId record_id = 0;
  SegmentId segment_id = 0;
  std::uint64_t offset = 0;
  Key key = 0;
  std::uint64_t version = 1;
  std::uint64_t length = 0;
  std::uint32_t crc32 = 0;
};

struct RecoveryReport {
  std::size_t segments_scanned = 0;
  std::size_t records_scanned = 0;
  std::size_t valid_records = 0;
  std::size_t torn_tail_bytes = 0;
  std::size_t journal_records = 0;
  std::size_t journal_corrupt_frames = 0;
  std::size_t active_records = 0;
  std::size_t orphan_records = 0;
  bool bitmap_snapshot_present = false;
  bool bitmap_snapshot_valid = false;
  bool bitmap_repaired = false;
  std::vector<SegmentId> obsolete_segments_removed;
  std::vector<MigrationId> completed_migrations;
  std::vector<RecordId> missing_active_records;
  std::vector<std::string> warnings;
};

struct MigrationResult {
  MigrationId migration_id = 0;
  SegmentId source_segment = 0;
  SegmentId destination_segment = 0;
  std::size_t moved_keys = 0;
  std::uint64_t moved_bytes = 0;
  std::vector<SegmentId> reclaimed_segments;
};

inline std::filesystem::path segment_file_path(const std::filesystem::path& directory,
                                               SegmentId segment_id) {
  return directory / ("segment-" + std::to_string(segment_id) + ".log");
}

}  // namespace lve
