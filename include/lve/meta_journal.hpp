#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

#include "lve/types.hpp"

namespace lve {

enum class JournalType : std::uint32_t {
  kSegmentCreated = 1,
  kRecordAppended = 2,
  kKeyCommitted = 3,
  kMigrationBegin = 4,
  kMigrationEntry = 5,
  kMigrationComplete = 6,
  kSegmentRetired = 7,
};

struct JournalEntry {
  JournalType type = JournalType::kSegmentCreated;
  std::uint64_t sequence = 0;
  MigrationId migration_id = 0;
  SegmentId segment_id = 0;
  RecordId record_id = 0;
  Key key = 0;
  RecordId old_record_id = 0;
  RecordId new_record_id = 0;
  std::uint64_t value = 0;
  std::uint64_t checksum = 0;
};

class MetaJournal {
public:
  static constexpr std::size_t kFrameSize = 84;

  explicit MetaJournal(std::filesystem::path path);
  ~MetaJournal();

  MetaJournal(const MetaJournal&) = delete;
  MetaJournal& operator=(const MetaJournal&) = delete;

  void open();
  void append(const JournalEntry& entry);
  void sync();
  const std::filesystem::path& path() const noexcept { return path_; }
  std::uint64_t next_sequence() const noexcept { return sequence_ + 1; }

  static std::vector<JournalEntry> replay(const std::filesystem::path& path,
                                         RecoveryReport* report = nullptr);

private:
  std::filesystem::path path_;
  int fd_ = -1;
  std::uint64_t sequence_ = 0;
};

}  // namespace lve
