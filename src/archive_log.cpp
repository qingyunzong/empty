#include "archive_log.hpp"

#include <chrono>
#include <vector>

#include "codec.hpp"
#include "crc32.hpp"
#include "format.hpp"

namespace metric_downsample {

namespace {

std::int64_t now_ns() {
  return static_cast<std::int64_t>(
      std::chrono::system_clock::now().time_since_epoch().count());
}

std::vector<std::uint8_t> encode_commit(const ArchiveCommit& commit) {
  codec::Writer writer;
  writer.put_u64(commit.job_id);
  writer.put_i64(commit.committed_at_ns != 0 ? commit.committed_at_ns
                                             : now_ns());
  writer.put_u32(format::kFormatVersion);
  writer.put_u64(commit.rollups.size());
  for (const auto& file : commit.rollups) {
    writer.put_i64(file.granularity_ns);
    writer.put_u64(file.size);
    writer.put_string(file.relative_path);
  }
  writer.put_u64(commit.segments.size());
  for (const auto& segment : commit.segments) {
    writer.put_u64(segment.segment_id);
    writer.put_u64(segment.point_count);
    writer.put_u64(segment.valid_bytes);
  }
  return writer.take();
}

bool decode_commit(const std::vector<std::uint8_t>& payload,
                   ArchiveCommit& commit) {
  codec::Reader reader(payload);
  std::uint32_t version = 0;
  std::uint64_t rollup_count = 0;
  std::uint64_t segment_count = 0;
  if (!reader.read_u64(commit.job_id) || !reader.read_i64(commit.committed_at_ns) ||
      !reader.read_u32(version) || version != format::kFormatVersion ||
      !reader.read_u64(rollup_count)) {
    return false;
  }

  commit.rollups.reserve(static_cast<std::size_t>(rollup_count));
  for (std::uint64_t i = 0; i < rollup_count; ++i) {
    RollupFileRef file;
    if (!reader.read_i64(file.granularity_ns) ||
        !reader.read_u64(file.size) ||
        !reader.read_string(file.relative_path)) {
      return false;
    }
    commit.rollups.push_back(std::move(file));
  }

  if (!reader.read_u64(segment_count)) return false;
  commit.segments.reserve(static_cast<std::size_t>(segment_count));
  for (std::uint64_t i = 0; i < segment_count; ++i) {
    SourceSegmentRef segment;
    if (!reader.read_u64(segment.segment_id) ||
        !reader.read_u64(segment.point_count) ||
        !reader.read_u64(segment.valid_bytes)) {
      return false;
    }
    commit.segments.push_back(segment);
  }
  return reader.eof();
}

}  // namespace

ArchiveLog::ArchiveLog(const std::filesystem::path& log_path) {
  std::filesystem::create_directories(log_path.parent_path());
  fd_.reset(file_util::open_file(log_path, O_RDWR | O_CREAT | O_CLOEXEC,
                                0644));
}

std::vector<ArchiveCommit> ArchiveLog::recover() {
  const std::uint64_t file_size = file_util::file_size(fd_.get());
  std::vector<ArchiveCommit> commits;
  std::uint64_t offset = 0;

  while (offset < file_size) {
    format::FrameHeader header{};
    if (!file_util::pread_exact(fd_.get(), &header, sizeof(header), offset)) {
      break;
    }
    if (header.magic != format::kCommitMagic ||
        header.payload_size > (64U * 1024U * 1024U)) {
      break;
    }

    std::vector<std::uint8_t> payload(header.payload_size);
    if (header.payload_size != 0 &&
        !file_util::pread_exact(fd_.get(), payload.data(), payload.size(),
                                offset + sizeof(header))) {
      break;
    }
    if (crc32::compute(payload.data(), payload.size()) !=
        header.payload_crc32) {
      break;
    }

    ArchiveCommit commit;
    if (!decode_commit(payload, commit)) {
      break;
    }
    commits.push_back(std::move(commit));
    offset += sizeof(header) + header.payload_size;
  }

  if (offset != file_size) {
    file_util::truncate_file(fd_.get(), offset);
  }
  end_offset_ = offset;
  return commits;
}

void ArchiveLog::append(const ArchiveCommit& commit) {
  std::vector<std::uint8_t> payload = encode_commit(commit);
  format::FrameHeader header{};
  header.magic = format::kCommitMagic;
  header.payload_size = static_cast<std::uint32_t>(payload.size());
  header.payload_crc32 = crc32::compute(payload.data(), payload.size());
  header.flags = 0;

  std::vector<std::uint8_t> frame;
  frame.reserve(sizeof(header) + payload.size());
  const auto* header_bytes = reinterpret_cast<const std::uint8_t*>(&header);
  frame.insert(frame.end(), header_bytes, header_bytes + sizeof(header));
  frame.insert(frame.end(), payload.begin(), payload.end());

  file_util::pwrite_all(fd_.get(), frame.data(), frame.size(), end_offset_);
  file_util::fsync_fd(fd_.get());
  end_offset_ += frame.size();
}

void ArchiveLog::sync() { file_util::fsync_fd(fd_.get()); }

}  // namespace metric_downsample
