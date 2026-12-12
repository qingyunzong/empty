#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "file_util.hpp"

namespace metric_downsample {

struct RollupFileRef {
  std::int64_t granularity_ns = 0;
  std::uint64_t size = 0;
  std::string relative_path;
};

struct SourceSegmentRef {
  std::uint64_t segment_id = 0;
  std::uint64_t point_count = 0;
  std::uint64_t valid_bytes = 0;
};

struct ArchiveCommit {
  std::uint64_t job_id = 0;
  std::int64_t committed_at_ns = 0;
  std::vector<RollupFileRef> rollups;
  std::vector<SourceSegmentRef> segments;
};

class ArchiveLog {
 public:
  explicit ArchiveLog(const std::filesystem::path& log_path);

  std::vector<ArchiveCommit> recover();
  void append(const ArchiveCommit& commit);
  void sync();

 private:
  file_util::Fd fd_;
  std::uint64_t end_offset_ = 0;
};

}  // namespace metric_downsample
