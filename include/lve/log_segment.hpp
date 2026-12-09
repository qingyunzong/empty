#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

#include "lve/types.hpp"

namespace lve {

struct RecordWrite {
  RecordId record_id = 0;
  Key key = 0;
  std::uint64_t version = 1;
};

class LogSegment {
public:
  static constexpr std::uint32_t kSegmentMagic = 0x3145564C;  // "LVE1"
  static constexpr std::uint32_t kRecordMagic = 0x3152564C;   // "LVR1"
  static constexpr std::uint32_t kFormatVersion = 1;
  static constexpr std::size_t kSegmentHeaderSize = 64;
  static constexpr std::size_t kRecordHeaderSize = 64;

  static std::shared_ptr<LogSegment> create(const std::filesystem::path& path,
                                            SegmentId segment_id);
  static std::shared_ptr<LogSegment> open(const std::filesystem::path& path,
                                          SegmentId segment_id);

  ~LogSegment();

  LogSegment(const LogSegment&) = delete;
  LogSegment& operator=(const LogSegment&) = delete;

  SegmentId id() const noexcept { return segment_id_; }
  const std::filesystem::path& path() const noexcept { return path_; }
  std::uint64_t byte_size() const noexcept { return size_; }
  bool unlinked() const noexcept { return unlinked_; }

  ValueLocation append_record(const RecordWrite& record, std::span<const std::byte> payload);
  std::vector<std::byte> read_range(std::uint64_t offset, std::uint64_t length) const;
  void sync();
  void unlink_file();

private:
  LogSegment(std::filesystem::path path, SegmentId segment_id, int write_fd, int read_fd,
             std::uint64_t initial_size);

  void write_segment_header();

  std::filesystem::path path_;
  SegmentId segment_id_;
  int write_fd_;
  int read_fd_;
  std::uint64_t size_;
  bool unlinked_ = false;
};

}  // namespace lve
