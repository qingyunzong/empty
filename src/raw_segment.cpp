#include "raw_segment.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include "crc32.hpp"

namespace metric_downsample {

std::filesystem::path raw_segment_path(const std::filesystem::path& directory,
                                      std::uint64_t segment_id) {
  return directory / ("segment-" + std::to_string(segment_id) + ".raw");
}

bool parse_raw_segment_filename(const std::string& filename,
                                std::uint64_t& segment_id) {
  const std::string prefix = "segment-";
  const std::string suffix = ".raw";
  if (filename.rfind(prefix, 0) != 0 ||
      filename.size() <= prefix.size() + suffix.size() ||
      filename.compare(filename.size() - suffix.size(), suffix.size(),
                       suffix) != 0) {
    return false;
  }

  const std::string number =
      filename.substr(prefix.size(),
                       filename.size() - prefix.size() - suffix.size());
  if (number.empty() ||
      std::any_of(number.begin(), number.end(),
                  [](unsigned char ch) { return ch < '0' || ch > '9'; })) {
    return false;
  }
  segment_id = std::stoull(number);
  return true;
}

RawSegment::RawSegment(std::uint64_t id, std::filesystem::path path,
                       file_util::Fd fd)
    : id_(id), path_(std::move(path)), fd_(std::move(fd)) {}

std::shared_ptr<RawSegment> RawSegment::create_new(
    std::uint64_t id, const std::filesystem::path& directory) {
  std::filesystem::create_directories(directory);
  const auto path = raw_segment_path(directory, id);
  int fd = file_util::open_file(
      path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  return std::make_shared<RawSegment>(id, path, file_util::Fd(fd));
}

std::shared_ptr<RawSegment> RawSegment::open_existing(
    std::uint64_t id, const std::filesystem::path& path) {
  int fd = file_util::open_file(path, O_RDWR | O_CLOEXEC);
  return std::make_shared<RawSegment>(id, path, file_util::Fd(fd));
}

void RawSegment::append(const format::RawPayload& payload) {
  format::RawFrameHeader header{};
  header.magic = format::kRawMagic;
  header.payload_size = sizeof(format::RawPayload);
  header.payload_crc32 =
      crc32::compute(&payload, sizeof(format::RawPayload));
  header.flags = 0;

  unsigned char frame[format::kRawFrameSize]{};
  std::memcpy(frame, &header, sizeof(header));
  std::memcpy(frame + sizeof(header), &payload, sizeof(payload));

  const std::uint64_t offset = committed_bytes_.load(std::memory_order_acquire);
  file_util::pwrite_all(fd_.get(), frame, sizeof(frame), offset);
  committed_bytes_.store(offset + sizeof(frame), std::memory_order_release);
  point_count_.fetch_add(1, std::memory_order_relaxed);
  last_sequence_.store(payload.sequence, std::memory_order_release);
}

void RawSegment::recover_tail() {
  const std::uint64_t file_size = file_util::file_size(fd_.get());
  std::uint64_t offset = 0;
  std::uint64_t count = 0;
  std::uint64_t last_sequence = 0;

  while (offset + sizeof(format::RawFrameHeader) <= file_size) {
    format::RawFrameHeader header{};
    if (!file_util::pread_exact(fd_.get(), &header, sizeof(header), offset)) {
      break;
    }
    if (header.magic != format::kRawMagic ||
        header.payload_size != sizeof(format::RawPayload)) {
      break;
    }

    format::RawPayload payload{};
    if (!file_util::pread_exact(fd_.get(), &payload, sizeof(payload),
                                offset + sizeof(header))) {
      break;
    }
    if (crc32::compute(&payload, sizeof(payload)) != header.payload_crc32) {
      break;
    }

    ++count;
    last_sequence = payload.sequence;
    offset += format::kRawFrameSize;
  }

  if (offset != file_size) {
    file_util::truncate_file(fd_.get(), offset);
  }
  committed_bytes_.store(offset, std::memory_order_release);
  point_count_.store(count, std::memory_order_release);
  last_sequence_.store(last_sequence, std::memory_order_release);
}

}  // namespace metric_downsample
