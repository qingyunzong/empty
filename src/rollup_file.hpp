#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

#include "format.hpp"

namespace metric_downsample {

class RollupFile {
 public:
  std::uint64_t job_id = 0;
  std::int64_t granularity_ns = 0;
  std::filesystem::path path;
  std::uint64_t disk_bytes = 0;
  std::vector<format::RollupRecord> records;

  static std::shared_ptr<RollupFile> write_new(
      const std::filesystem::path& rollup_root, std::uint64_t job_id,
      std::int64_t granularity_ns,
      std::vector<format::RollupRecord> records);

  static std::shared_ptr<RollupFile> load(const std::filesystem::path& path);
};

std::filesystem::path rollup_tier_directory(
    const std::filesystem::path& rollup_root, std::int64_t granularity_ns);

std::filesystem::path rollup_file_path(
    const std::filesystem::path& rollup_root, std::int64_t granularity_ns,
    std::uint64_t job_id);

}  // namespace metric_downsample
