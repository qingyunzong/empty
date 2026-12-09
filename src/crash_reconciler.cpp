#include "lve/crash_reconciler.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <algorithm>
#include <array>
#include <optional>
#include <string_view>

#include "lve/bitmap_store.hpp"
#include "lve/codec.hpp"
#include "lve/crc32.hpp"
#include "lve/file_util.hpp"
#include "lve/log_segment.hpp"

namespace lve {
namespace {

bool pread_exact(int descriptor, std::uint64_t offset, std::span<std::byte> buffer) {
  std::size_t completed = 0;
  while (completed < buffer.size()) {
    const ssize_t count = ::pread(descriptor, buffer.data() + completed,
                                  buffer.size() - completed,
                                  static_cast<off_t>(offset + completed));
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    if (count == 0) {
      return false;
    }
    completed += static_cast<std::size_t>(count);
  }
  return true;
}

void scan_segment_file(const std::filesystem::path& path, RecoveryReport& report,
                       std::vector<ScannedRecord>& records) {
  const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (descriptor < 0) {
    report.warnings.push_back("cannot open segment " + path.string() + ": " + std::strerror(errno));
    return;
  }

  try {
    struct stat status {};
    if (::fstat(descriptor, &status) != 0) {
      report.warnings.push_back("cannot stat segment " + path.string());
      return;
    }
    const std::uint64_t file_size = static_cast<std::uint64_t>(status.st_size);
    std::array<std::byte, LogSegment::kSegmentHeaderSize> header{};
    if (!pread_exact(descriptor, 0, header)) {
      report.warnings.push_back("segment header is incomplete: " + path.string());
      report.torn_tail_bytes += file_size;
      return;
    }
    if (std::memcmp(header.data(), "LVESEG1", 8) != 0 ||
        codec::get_u32(header, 8) != LogSegment::kFormatVersion ||
        codec::get_u32(header, 12) != LogSegment::kSegmentHeaderSize ||
        codec::get_u32(header, 32) !=
            crc32_ieee(std::span<const std::byte>(header.data(), 32))) {
      report.warnings.push_back("invalid segment header: " + path.string());
      return;
    }
    const SegmentId header_segment_id = codec::get_u64(header, 16);
    ++report.segments_scanned;

    std::uint64_t position = LogSegment::kSegmentHeaderSize;
    while (position < file_size) {
      std::array<std::byte, LogSegment::kRecordHeaderSize> record_header{};
      if (!pread_exact(descriptor, position, record_header)) {
        report.torn_tail_bytes += file_size - position;
        report.warnings.push_back("torn record header in " + path.string());
        break;
      }
      if (codec::get_u32(record_header, 0) != LogSegment::kRecordMagic ||
          codec::get_u32(record_header, 4) != LogSegment::kFormatVersion ||
          codec::get_u32(record_header, 8) != LogSegment::kRecordHeaderSize) {
        report.torn_tail_bytes += file_size - position;
        report.warnings.push_back("invalid record frame in " + path.string());
        break;
      }
      const std::uint32_t stored_header_crc = codec::get_u32(record_header, 52);
      const std::uint32_t actual_header_crc =
          crc32_ieee(std::span<const std::byte>(record_header.data(), 52));
      if (stored_header_crc != actual_header_crc) {
        report.torn_tail_bytes += file_size - position;
        report.warnings.push_back("record header CRC mismatch in " + path.string());
        break;
      }

      const RecordId record_id = codec::get_u64(record_header, 16);
      const Key key = codec::get_u64(record_header, 24);
      const std::uint64_t version = codec::get_u64(record_header, 32);
      const std::uint64_t payload_length = codec::get_u64(record_header, 40);
      const std::uint32_t stored_payload_crc = codec::get_u32(record_header, 48);
      const std::uint64_t payload_offset = position + LogSegment::kRecordHeaderSize;
      if (payload_length > file_size - payload_offset) {
        report.torn_tail_bytes += file_size - position;
        report.warnings.push_back("torn payload for record " + std::to_string(record_id));
        break;
      }

      std::vector<std::byte> payload(static_cast<std::size_t>(payload_length));
      if (!pread_exact(descriptor, payload_offset, payload)) {
        report.torn_tail_bytes += file_size - payload_offset;
        report.warnings.push_back("short payload read for record " + std::to_string(record_id));
        break;
      }
      ++report.records_scanned;
      if (crc32_ieee(payload) != stored_payload_crc) {
        report.warnings.push_back("payload CRC mismatch for record " + std::to_string(record_id));
        continue;
      }
      ++report.valid_records;
      records.push_back(ScannedRecord{
          record_id,
          header_segment_id,
          payload_offset,
          key,
          version,
          payload_length,
          stored_payload_crc,
      });
      position = payload_offset + payload_length;
    }
  } catch (const std::exception& error) {
    report.warnings.push_back(std::string("scan failed for ") + path.string() + ": " + error.what());
  }
  ::close(descriptor);
}

std::optional<SegmentId> parse_segment_name(const std::filesystem::path& path) {
  const std::string name = path.filename().string();
  constexpr std::string_view prefix = "segment-";
  constexpr std::string_view suffix = ".log";
  if (name.rfind(prefix, 0) != 0 || name.size() < prefix.size() + suffix.size() ||
      name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
    return std::nullopt;
  }
  const std::string digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
  if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) {
    return std::nullopt;
  }
  return static_cast<SegmentId>(std::stoull(digits));
}

}  // namespace

ReconciledState CrashReconciler::reconcile(const std::filesystem::path& directory,
                                           ReconcileOptions options) {
  ReconciledState state;
  const std::filesystem::path segments_directory = directory / "segments";
  const std::filesystem::path metadata_directory = directory / "meta";
  file_util::ensure_directory(segments_directory);
  file_util::ensure_directory(metadata_directory);

  state.journal = MetaJournal::replay(metadata_directory / "journal.log", &state.report);

  std::vector<std::filesystem::path> segment_paths;
  for (const auto& entry : std::filesystem::directory_iterator(segments_directory)) {
    if (entry.is_regular_file() && parse_segment_name(entry.path()).has_value()) {
      segment_paths.push_back(entry.path());
    }
  }
  std::sort(segment_paths.begin(), segment_paths.end());
  for (const auto& path : segment_paths) {
    scan_segment_file(path, state.report, state.records);
  }

  for (const ScannedRecord& record : state.records) {
    state.records_by_id.emplace(record.record_id, record);
  }

  std::map<MigrationId, JournalEntry> migration_begins;
  std::set<MigrationId> completed_migrations;
  for (const JournalEntry& entry : state.journal) {
    switch (entry.type) {
      case JournalType::kMigrationBegin:
        migration_begins.emplace(entry.migration_id, entry);
        break;
      case JournalType::kMigrationComplete:
        completed_migrations.insert(entry.migration_id);
        state.report.completed_migrations.push_back(entry.migration_id);
        break;
      case JournalType::kKeyCommitted:
      case JournalType::kMigrationEntry:
        if (entry.new_record_id != 0) {
          state.latest_by_key[entry.key] = entry.new_record_id;
        }
        break;
      case JournalType::kSegmentRetired:
        state.journal_retired_segments.insert(entry.segment_id);
        break;
      case JournalType::kSegmentCreated:
      case JournalType::kRecordAppended:
        break;
    }
  }

  std::uint64_t maximum_record_id = 0;
  for (const ScannedRecord& record : state.records) {
    maximum_record_id = std::max(maximum_record_id, record.record_id);
  }
  for (const auto& [key, record_id] : state.latest_by_key) {
    maximum_record_id = std::max(maximum_record_id, record_id);
  }
  state.bitmap.reserve_ids(maximum_record_id);
  for (const auto& [key, record_id] : state.latest_by_key) {
    const auto record_it = state.records_by_id.find(record_id);
    if (record_it == state.records_by_id.end()) {
      state.report.missing_active_records.push_back(record_id);
      state.report.warnings.push_back("active record is missing or corrupt: " +
                                     std::to_string(record_id) + " for key " + std::to_string(key));
      continue;
    }
    state.bitmap.set(record_id, true);
  }
  state.report.active_records = state.bitmap.active_count();
  state.report.orphan_records = state.report.valid_records - state.report.active_records;

  std::set<SegmentId> candidates = state.journal_retired_segments;
  for (const MigrationId migration_id : completed_migrations) {
    const auto begin_it = migration_begins.find(migration_id);
    if (begin_it != migration_begins.end() && begin_it->second.segment_id != 0) {
      candidates.insert(begin_it->second.segment_id);
    }
  }

  for (const SegmentId candidate : candidates) {
    bool still_referenced = false;
    for (const auto& [key, record_id] : state.latest_by_key) {
      const auto record_it = state.records_by_id.find(record_id);
      if (record_it != state.records_by_id.end() &&
          record_it->second.segment_id == candidate) {
        still_referenced = true;
        break;
      }
    }
    if (!still_referenced) {
      state.obsolete_segments.insert(candidate);
    }
  }

  if (options.remove_obsolete_segments) {
    for (const SegmentId segment_id : state.obsolete_segments) {
      const std::filesystem::path path = segment_file_path(segments_directory, segment_id);
      std::error_code error;
      std::filesystem::remove(path, error);
      if (error && error != std::errc::no_such_file_or_directory) {
        state.report.warnings.push_back("failed to remove obsolete segment " + path.string() +
                                        ": " + error.message());
      } else {
        state.report.obsolete_segments_removed.push_back(segment_id);
      }
    }
    if (!state.obsolete_segments.empty()) {
      file_util::fsync_directory(segments_directory);
    }
  }

  if (options.repair_bitmap) {
    BitmapStore store(metadata_directory);
    std::optional<ActiveBitmap> snapshot = store.load();
    state.report.bitmap_snapshot_present =
        std::filesystem::exists(store.path());
    state.report.bitmap_snapshot_valid = snapshot.has_value();
    store.save(state.bitmap);
    state.report.bitmap_repaired = true;
  }

  return state;
}

}  // namespace lve
