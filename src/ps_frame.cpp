#include "ps_frame.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ps_column_store::internal {

namespace {

ssize_t read_full_at(int fd, void* buffer, std::size_t size, uint64_t offset) {
  auto* ptr = static_cast<uint8_t*>(buffer);
  std::size_t done = 0;
  while (done < size) {
    ssize_t result = ::pread(fd, ptr + done, size - done,
                             static_cast<off_t>(offset + done));
    if (result == 0) return static_cast<ssize_t>(done);
    if (result < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    done += static_cast<std::size_t>(result);
  }
  return static_cast<ssize_t>(done);
}

}  // namespace

int open_append_log(const fs::path& path) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_APPEND,
                        0644);
  if (fd < 0) {
    throw_error(std::string("open log failed: ") + path.string() + ": " +
                std::strerror(errno));
  }
  return fd;
}

void append_frame(int fd, uint32_t kind, uint64_t sequence,
                  uint64_t row_offset, uint64_t row_count,
                  uint32_t column_count, const std::vector<uint8_t>& payload) {
  FrameHeader header{};
  std::memcpy(header.magic, kFrameMagic, sizeof(kFrameMagic));
  header.version = kFrameVersion;
  header.header_size = static_cast<uint16_t>(sizeof(FrameHeader));
  header.kind = kind;
  header.flags = 0;
  header.sequence = sequence;
  header.row_offset = row_offset;
  header.row_count = row_count;
  header.column_count = column_count;
  header.payload_len = payload.size();
  header.header_crc = crc32_ieee(&header, offsetof(FrameHeader, header_crc));

  write_all_fd(fd, &header, sizeof(header));
  if (!payload.empty()) {
    write_all_fd(fd, payload.data(), payload.size());
  }
  const uint32_t payload_crc = crc32_ieee(payload.data(), payload.size());
  uint8_t crc_bytes[4];
  put_u32_le(crc_bytes, payload_crc);
  write_all_fd(fd, crc_bytes, sizeof(crc_bytes));
}

std::vector<FrameRecord> recover_frames(const fs::path& path,
                                        bool truncate_tail) {
  if (!fs::exists(path)) {
    return {};
  }

  const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    throw_error(std::string("open recovery log failed: ") + path.string() +
                ": " + std::strerror(errno));
  }

  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    const int saved = errno;
    ::close(fd);
    throw_error(std::string("fstat log failed: ") + std::strerror(saved));
  }
  const uint64_t file_size = static_cast<uint64_t>(st.st_size);

  std::vector<FrameRecord> records;
  uint64_t good_end = 0;
  uint64_t offset = 0;

  while (file_size - offset >= sizeof(FrameHeader)) {
    FrameHeader header{};
    ssize_t header_read =
        read_full_at(fd, &header, sizeof(header), offset);
    if (header_read != static_cast<ssize_t>(sizeof(header))) {
      break;
    }

    const uint32_t expected_header_crc = header.header_crc;
    header.header_crc = 0;
    const uint32_t actual_header_crc =
        crc32_ieee(&header, offsetof(FrameHeader, header_crc));
    header.header_crc = expected_header_crc;

    if (std::memcmp(header.magic, kFrameMagic, sizeof(kFrameMagic)) != 0 ||
        header.version != kFrameVersion ||
        header.header_size != sizeof(FrameHeader) ||
        actual_header_crc != expected_header_crc) {
      break;
    }

    const uint64_t remaining = file_size - offset;
    if (remaining < sizeof(FrameHeader) + sizeof(uint32_t)) {
      break;
    }
    if (header.payload_len >
        remaining - sizeof(FrameHeader) - sizeof(uint32_t)) {
      break;
    }
    const uint64_t frame_length =
        sizeof(FrameHeader) + header.payload_len + sizeof(uint32_t);

    std::vector<uint8_t> body(static_cast<std::size_t>(header.payload_len) + 4U);
    ssize_t body_read =
        read_full_at(fd, body.data(), body.size(), offset + sizeof(FrameHeader));
    if (body_read != static_cast<ssize_t>(body.size())) {
      break;
    }

    const uint32_t expected_payload_crc =
        get_u32_le(body.data() + header.payload_len);
    const uint32_t actual_payload_crc =
        crc32_ieee(body.data(), static_cast<std::size_t>(header.payload_len));
    if (actual_payload_crc != expected_payload_crc) {
      break;
    }

    FrameRecord record;
    record.offset = offset;
    record.end = offset + frame_length;
    record.kind = header.kind;
    record.sequence = header.sequence;
    record.row_offset = header.row_offset;
    record.row_count = header.row_count;
    record.column_count = header.column_count;
    record.payload.assign(body.begin(),
                          body.begin() + static_cast<std::ptrdiff_t>(
                                             header.payload_len));
    records.push_back(std::move(record));

    good_end = record.end;
    offset = good_end;
  }

  if (truncate_tail && file_size != good_end) {
    if (::ftruncate(fd, static_cast<off_t>(good_end)) != 0) {
      const int saved = errno;
      ::close(fd);
      throw_error(std::string("truncate corrupt log tail failed: ") +
                  std::strerror(saved));
    }
    if (::fsync(fd) != 0) {
      const int saved = errno;
      ::close(fd);
      throw_error(std::string("fsync truncated log failed: ") +
                  std::strerror(saved));
    }
  }

  if (::close(fd) != 0) {
    throw_error(std::string("close recovery log failed: ") +
                std::strerror(errno));
  }
  return records;
}

}  // namespace ps_column_store::internal
