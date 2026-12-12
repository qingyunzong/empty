#include "rollup_file.hpp"

#include <cstddef>
#include <string>
#include <utility>

#include "crash_hook.hpp"
#include "crc32.hpp"
#include "file_util.hpp"

namespace metric_downsample {

std::filesystem::path rollup_tier_directory(
    const std::filesystem::path& rollup_root, std::int64_t granularity_ns) {
  return rollup_root / std::to_string(granularity_ns);
}

std::filesystem::path rollup_file_path(
    const std::filesystem::path& rollup_root, std::int64_t granularity_ns,
    std::uint64_t job_id) {
  return rollup_tier_directory(rollup_root, granularity_ns) /
         ("job-" + std::to_string(job_id) + ".rdb");
}

std::shared_ptr<RollupFile> RollupFile::write_new(
    const std::filesystem::path& rollup_root, std::uint64_t job_id,
    std::int64_t granularity_ns,
    std::vector<format::RollupRecord> records) {
  const auto directory = rollup_tier_directory(rollup_root, granularity_ns);
  std::filesystem::create_directories(directory);
  const auto final_path = rollup_file_path(rollup_root, granularity_ns, job_id);
  const auto temp_path =
      directory / (".job-" + std::to_string(job_id) + "-" +
                   std::to_string(granularity_ns) + "-" +
                   std::to_string(::getpid()) + ".tmp");

  for (auto& record : records) {
    record.crc32 = crc32::compute(&record, offsetof(format::RollupRecord, crc32));
    record.reserved = 0;
  }

  format::RollupFileHeader header{};
  header.magic = format::kRollupMagic;
  header.version = format::kFormatVersion;
  header.header_size = sizeof(format::RollupFileHeader);
  header.record_size = sizeof(format::RollupRecord);
  header.job_id = job_id;
  header.granularity_ns = granularity_ns;
  header.record_count = static_cast<std::uint64_t>(records.size());
  header.header_crc32 =
      crc32::compute(&header, offsetof(format::RollupFileHeader,
                                       header_crc32));
  header.reserved = 0;

  {
    file_util::Fd fd(file_util::open_file(
        temp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644));
    file_util::write_all(fd.get(), &header, sizeof(header));
    if (!records.empty()) {
      file_util::write_all(fd.get(), records.data(),
                           records.size() * sizeof(format::RollupRecord));
    }
    file_util::fsync_fd(fd.get());
  }

  test_support::crash_point("after_rollup_write");

  std::filesystem::rename(temp_path, final_path);
  file_util::fsync_directory(directory);
  file_util::fsync_directory(rollup_root);

  test_support::crash_point("after_rollup_rename");

  auto result = std::make_shared<RollupFile>();
  result->job_id = job_id;
  result->granularity_ns = granularity_ns;
  result->path = final_path;
  result->disk_bytes =
      sizeof(format::RollupFileHeader) +
      records.size() * sizeof(format::RollupRecord);
  result->records = std::move(records);
  return result;
}

std::shared_ptr<RollupFile> RollupFile::load(
    const std::filesystem::path& path) {
  file_util::Fd fd(file_util::open_file(path, O_RDONLY | O_CLOEXEC));
  const std::uint64_t size = file_util::file_size(fd.get());

  format::RollupFileHeader header{};
  file_util::pread_all(fd.get(), &header, sizeof(header), 0);
  if (header.magic != format::kRollupMagic ||
      header.version != format::kFormatVersion ||
      header.header_size != sizeof(format::RollupFileHeader) ||
      header.record_size != sizeof(format::RollupRecord)) {
    throw std::runtime_error("invalid rollup header: " + path.string());
  }

  const std::uint32_t expected_header_crc = crc32::compute(
      &header, offsetof(format::RollupFileHeader, header_crc32));
  if (expected_header_crc != header.header_crc32) {
    throw std::runtime_error("rollup header CRC mismatch: " + path.string());
  }

  const std::uint64_t expected_size =
      header.header_size +
      header.record_count * sizeof(format::RollupRecord);
  if (size != expected_size) {
    throw std::runtime_error("rollup size mismatch: " + path.string());
  }

  auto result = std::make_shared<RollupFile>();
  result->job_id = header.job_id;
  result->granularity_ns = header.granularity_ns;
  result->path = path;
  result->disk_bytes = size;
  result->records.resize(static_cast<std::size_t>(header.record_count));
  if (header.record_count != 0) {
    file_util::pread_all(
        fd.get(), result->records.data(),
        result->records.size() * sizeof(format::RollupRecord),
        header.header_size);
  }

  for (const auto& record : result->records) {
    const std::uint32_t expected_crc = crc32::compute(
        &record, offsetof(format::RollupRecord, crc32));
    if (expected_crc != record.crc32) {
      throw std::runtime_error("rollup record CRC mismatch: " + path.string());
    }
  }

  return result;
}

}  // namespace metric_downsample
