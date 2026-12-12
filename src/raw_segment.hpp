#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

#include "file_util.hpp"
#include "format.hpp"

namespace metric_downsample {

class RawSegment {
 public:
  RawSegment(std::uint64_t id, std::filesystem::path path,
             file_util::Fd fd);

  static std::shared_ptr<RawSegment> create_new(
      std::uint64_t id, const std::filesystem::path& directory);
  static std::shared_ptr<RawSegment> open_existing(
      std::uint64_t id, const std::filesystem::path& path);

  std::uint64_t id() const noexcept { return id_; }
  const std::filesystem::path& path() const noexcept { return path_; }
  int fd() const noexcept { return fd_.get(); }
  std::uint64_t committed_bytes() const noexcept {
    return committed_bytes_.load(std::memory_order_acquire);
  }
  std::uint64_t point_count() const noexcept {
    return point_count_.load(std::memory_order_acquire);
  }
  std::uint64_t last_sequence() const noexcept {
    return last_sequence_.load(std::memory_order_acquire);
  }

  void append(const format::RawPayload& payload);
  void recover_tail();

  template <typename Visitor>
  void for_each_record(Visitor&& visitor) const {
    const std::uint64_t end = committed_bytes_.load(std::memory_order_acquire);
    std::uint64_t offset = 0;

    while (offset + sizeof(format::RawFrameHeader) <= end) {
      format::RawFrameHeader header{};
      if (!file_util::pread_exact(fd_.get(), &header, sizeof(header), offset)) {
        return;
      }
      if (header.magic != format::kRawMagic ||
          header.payload_size != sizeof(format::RawPayload)) {
        return;
      }

      format::RawPayload payload{};
      if (!file_util::pread_exact(fd_.get(), &payload, sizeof(payload),
                                  offset + sizeof(header))) {
        return;
      }

      visitor(payload);
      offset += format::kRawFrameSize;
    }
  }

  bool archived = false;

 private:
  std::uint64_t id_;
  std::filesystem::path path_;
  file_util::Fd fd_;
  std::atomic<std::uint64_t> committed_bytes_{0};
  std::atomic<std::uint64_t> point_count_{0};
  std::atomic<std::uint64_t> last_sequence_{0};
};

std::filesystem::path raw_segment_path(const std::filesystem::path& directory,
                                      std::uint64_t segment_id);

bool parse_raw_segment_filename(const std::string& filename,
                                std::uint64_t& segment_id);

}  // namespace metric_downsample
