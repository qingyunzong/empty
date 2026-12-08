#pragma once

#include "segment.hpp"
#include "ttlstore/store.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace ttlstore::detail {

struct ManifestData {
  std::uint64_t generation{0};
  Sequence last_seq{0};
  Sequence checkpoint_seq{0};
  SegmentId next_id{1};
  std::vector<SegmentInfo> records;
};

struct RecoveredState {
  bool had_manifest{false};
  ManifestData manifest;
  std::map<SegmentId, std::shared_ptr<SegmentData>> segments;
  std::vector<Entry> wal_records;
  Sequence max_wal_seq{0};
};

class DiskBackend {
 public:
  DiskBackend(std::filesystem::path directory, bool sync_writes, FailPointHook failpoint);
  ~DiskBackend();

  DiskBackend(const DiskBackend&) = delete;
  DiskBackend& operator=(const DiskBackend&) = delete;

  [[nodiscard]] RecoveredState recover();

  void append_wal(const Entry& entry);
  void checkpoint_wal();
  void write_manifest(const ManifestData& manifest);
  void write_segment(const SegmentData& segment);

  [[nodiscard]] std::filesystem::path segment_path(SegmentId id) const;
  void remove_segment_artifact(SegmentId id);
  void cleanup_orphans(const std::set<SegmentId>& referenced);
  void sync_directory() const;

  [[nodiscard]] const std::filesystem::path& directory() const noexcept { return directory_; }

 private:
  void open_wal();
  void close_wal();
  void truncate_wal_at(std::uint64_t offset);
  void maybe_fail(FailPoint point) const;
  void write_file_durable(const std::filesystem::path& path,
                          const std::vector<std::uint8_t>& bytes) const;

  std::filesystem::path directory_;
  std::filesystem::path manifest_path_;
  std::filesystem::path wal_path_;
  bool sync_writes_{false};
  FailPointHook failpoint_;
  int wal_fd_{-1};
  std::uint64_t wal_end_{0};
};

}  // namespace ttlstore::detail
