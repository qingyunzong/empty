#include "lve/log_segment.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>

#include "lve/codec.hpp"
#include "lve/crash_hooks.hpp"
#include "lve/crc32.hpp"
#include "lve/file_util.hpp"

namespace lve {
namespace {

void close_descriptor(int& descriptor) {
  if (descriptor >= 0) {
    ::close(descriptor);
    descriptor = -1;
  }
}

}  // namespace

LogSegment::LogSegment(std::filesystem::path path, SegmentId segment_id, int write_fd,
                       int read_fd, std::uint64_t initial_size)
    : path_(std::move(path)),
      segment_id_(segment_id),
      write_fd_(write_fd),
      read_fd_(read_fd),
      size_(initial_size) {}

LogSegment::~LogSegment() {
  close_descriptor(write_fd_);
  close_descriptor(read_fd_);
}

std::shared_ptr<LogSegment> LogSegment::create(const std::filesystem::path& path,
                                              SegmentId segment_id) {
  file_util::ensure_directory(path.parent_path());
  const int write_fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (write_fd < 0) {
    throw LveError("create segment failed: " + path.string() + ": " + std::strerror(errno));
  }
  const int read_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (read_fd < 0) {
    const int saved = errno;
    ::close(write_fd);
    throw LveError("open segment for read failed: " + path.string() + ": " +
                   std::strerror(saved));
  }
  auto segment = std::shared_ptr<LogSegment>(
      new LogSegment(path, segment_id, write_fd, read_fd, kSegmentHeaderSize));
  segment->write_segment_header();
  segment->sync();
  return segment;
}

std::shared_ptr<LogSegment> LogSegment::open(const std::filesystem::path& path,
                                             SegmentId segment_id) {
  const int write_fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
  if (write_fd < 0) {
    throw LveError("open segment for append failed: " + path.string() + ": " +
                   std::strerror(errno));
  }
  const int read_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (read_fd < 0) {
    const int saved = errno;
    ::close(write_fd);
    throw LveError("open segment for read failed: " + path.string() + ": " +
                   std::strerror(saved));
  }
  struct stat status {};
  if (::fstat(read_fd, &status) != 0) {
    const int saved = errno;
    ::close(write_fd);
    ::close(read_fd);
    throw LveError("fstat segment failed: " + path.string() + ": " + std::strerror(saved));
  }
  return std::shared_ptr<LogSegment>(
      new LogSegment(path, segment_id, write_fd, read_fd, static_cast<std::uint64_t>(status.st_size)));
}

void LogSegment::write_segment_header() {
  std::vector<std::byte> header;
  header.reserve(kSegmentHeaderSize);
  codec::put_bytes(header, "LVESEG1", 8);
  codec::put_u32(header, kFormatVersion);
  codec::put_u32(header, static_cast<std::uint32_t>(kSegmentHeaderSize));
  codec::put_u64(header, segment_id_);
  codec::put_u64(header, 0);  // flags
  const std::uint32_t checksum = crc32_ieee(std::span<const std::byte>(header.data(), 32));
  codec::put_u32(header, checksum);
  if (header.size() != kSegmentHeaderSize) {
    header.resize(kSegmentHeaderSize, std::byte{0});
  }
  file_util::write_all(write_fd_, header);
  size_ = kSegmentHeaderSize;
}

ValueLocation LogSegment::append_record(const RecordWrite& record,
                                       std::span<const std::byte> payload) {
  const std::uint64_t payload_crc = crc32_ieee(payload);
  std::vector<std::byte> header;
  header.reserve(kRecordHeaderSize);
  codec::put_u32(header, kRecordMagic);
  codec::put_u32(header, kFormatVersion);
  codec::put_u32(header, static_cast<std::uint32_t>(kRecordHeaderSize));
  codec::put_u32(header, 0);  // reserved
  codec::put_u64(header, record.record_id);
  codec::put_u64(header, record.key);
  codec::put_u64(header, record.version);
  codec::put_u64(header, static_cast<std::uint64_t>(payload.size()));
  codec::put_u32(header, static_cast<std::uint32_t>(payload_crc));
  const std::uint32_t header_crc =
      crc32_ieee(std::span<const std::byte>(header.data(), 52));
  codec::put_u32(header, header_crc);
  // Remaining 8 bytes are reserved zero padding.
  header.resize(kRecordHeaderSize, std::byte{0});

  const std::uint64_t offset = size_;
  LVE_CRASH_POINT("segment:before_record_write");
  file_util::write_all(write_fd_, header);
  file_util::write_all(write_fd_, payload);
  size_ += kRecordHeaderSize + payload.size();
  LVE_CRASH_POINT("segment:after_payload_write");
  sync();
  LVE_CRASH_POINT("segment:after_fsync");

  return ValueLocation{
      segment_id_,
      offset + kRecordHeaderSize,
      payload.size(),
      static_cast<std::uint32_t>(payload_crc),
      record.record_id,
      record.version,
  };
}

std::vector<std::byte> LogSegment::read_range(std::uint64_t offset, std::uint64_t length) const {
  std::vector<std::byte> result(static_cast<std::size_t>(length));
  std::size_t completed = 0;
  while (completed < result.size()) {
    const ssize_t count = ::pread(read_fd_, result.data() + completed, result.size() - completed,
                                  static_cast<off_t>(offset + completed));
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw LveError("pread segment failed: " + path_.string() + ": " + std::strerror(errno));
    }
    if (count == 0) {
      throw LveError("short read in segment " + path_.string());
    }
    completed += static_cast<std::size_t>(count);
  }
  return result;
}

void LogSegment::sync() {
  file_util::fsync_fd(write_fd_);
}

void LogSegment::unlink_file() {
  if (unlinked_) {
    return;
  }
  if (::unlink(path_.c_str()) != 0 && errno != ENOENT) {
    throw LveError("unlink segment failed: " + path_.string() + ": " + std::strerror(errno));
  }
  unlinked_ = true;
}

}  // namespace lve
