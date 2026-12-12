#pragma once

#include "format.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace fwimg {

// Streaming validator for the FWIMAGE1 container.
//
// feed() may be called with any sequence of chunk sizes, including one byte at
// a time and one complete image.  The resulting Result (including the precise
// error offset) is identical for all equivalent chunkings.  Payload bytes are
// counted and skipped, never copied, so a 50 MiB image only costs a few small
// metadata buffers.
class Parser {
 public:
  explicit Parser(std::size_t max_partitions = kMaxPartitions);

  Parser(const Parser&) = delete;
  Parser& operator=(const Parser&) = delete;
  Parser(Parser&& other) noexcept;
  Parser& operator=(Parser&& other) noexcept;

  // Consumes as much of bytes as possible.  Once the declared image is
  // complete, an empty feed is harmless; a non-empty feed reports
  // trailing_data at exactly total_size.
  FeedStatus feed(std::span<const std::byte> bytes);
  FeedStatus feed(const void* data, std::size_t size) {
    return feed(std::span<const std::byte>{static_cast<const std::byte*>(data),
                                           size});
  }

  // Signals end of input.  If the declared stream is not complete, reports a
  // truncated_header or truncated_image error.  Safe to call repeatedly.
  const Result& finish() noexcept;

  [[nodiscard]] const Result& result() const noexcept { return result_; }
  [[nodiscard]] const Error& error() const noexcept { return result_.error; }
  [[nodiscard]] const ImageInfo& image() const noexcept {
    return result_.image;
  }
  [[nodiscard]] bool complete() const noexcept {
    return state_ == State::complete;
  }
  [[nodiscard]] bool failed() const noexcept {
    return state_ == State::failed;
  }
  [[nodiscard]] FeedStatus status() const noexcept;
  [[nodiscard]] std::uint64_t bytes_consumed() const noexcept {
    return position_;
  }
  [[nodiscard]] std::size_t max_partitions() const noexcept {
    return max_partitions_;
  }

  // Resident dynamic memory held by this instance plus the object itself.
  // The parser's hard cap is below 2 MiB for every accepted configuration.
  [[nodiscard]] std::size_t memory_footprint() const noexcept;

  void reset();

 private:
  enum class State : std::uint8_t {
    header,
    gap,
    table,
    body,
    complete,
    failed,
  };

  FeedStatus fail(ErrorCode code, std::uint64_t offset,
                  std::uint64_t field_offset,
                  std::uint32_t partition_index = kNoPartition) noexcept;
  void parse_header();
  void parse_table();

  std::array<std::byte, kHeaderSize> header_{};
  std::vector<std::byte> table_;
  std::size_t table_read_ = 0;
  std::size_t max_partitions_ = kMaxPartitions;
  std::uint64_t position_ = 0;
  std::uint64_t gap_target_ = 0;
  State state_ = State::header;
  Result result_{};
};

// Convenience one-shot validator.  Equivalent to feeding the whole buffer and
// calling finish().
[[nodiscard]] Result parse(std::span<const std::byte> bytes,
                           std::size_t max_partitions = kMaxPartitions);

[[nodiscard]] inline Result parse(const void* data, std::size_t size,
                                  std::size_t max_partitions = kMaxPartitions) {
  return parse(std::span<const std::byte>{static_cast<const std::byte*>(data),
                                          size},
               max_partitions);
}

}  // namespace fwimg
