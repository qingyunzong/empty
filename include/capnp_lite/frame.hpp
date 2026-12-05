#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "error.hpp"
#include "word.hpp"

namespace capnp_lite {

struct SegmentDescriptor {
  std::uint64_t byteOffset;  // Offset from the start of the frame buffer.
  std::uint32_t wordCount;
};

struct ParsedFrame {
  std::vector<SegmentDescriptor> segments;
  std::uint64_t headerBytes;
};

[[nodiscard]] inline std::uint64_t alignToWord(std::uint64_t bytes) noexcept {
  return (bytes + 7u) & ~std::uint64_t{7};
}

// Parses the standard Cap'n Proto message framing:
//   u32  segmentCount - 1
//   u32  segment size in words, repeated segmentCount times
//   pad  to the next 64-bit boundary
//   segment data, each word stored little-endian
inline ParsedFrame parseFrame(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size < 4u) {
    throw ValidationError(ErrorCode::FrameTooSmall,
                          "frame must contain at least the segment-count word");
  }

  const std::uint32_t rawCount = loadLE32(data);
  const std::uint64_t segmentCount = static_cast<std::uint64_t>(rawCount) + 1u;

  const std::uint64_t headerRaw = 4u + 4u * segmentCount;
  if (headerRaw > size) {
    throw ValidationError(ErrorCode::BadSegmentCount,
                          "segment table does not fit in the frame");
  }

  const std::uint64_t headerBytes = alignToWord(headerRaw);
  if (headerBytes > size) {
    throw ValidationError(ErrorCode::FrameTooSmall,
                          "frame ends before the 64-bit alignment padding");
  }

  ParsedFrame parsed;
  parsed.headerBytes = headerBytes;
  parsed.segments.resize(static_cast<std::size_t>(segmentCount));

  const std::uint64_t available = static_cast<std::uint64_t>(size) - headerBytes;
  std::uint64_t consumed = 0;

  for (std::uint64_t i = 0; i < segmentCount; ++i) {
    const std::uint64_t sizeIndex = 4u + 4u * i;
    const std::uint32_t wordCount =
        loadLE32(data + static_cast<std::size_t>(sizeIndex));
    const std::uint64_t segmentBytes =
        static_cast<std::uint64_t>(wordCount) * 8u;
    if (segmentBytes > available - consumed) {
      throw ValidationError(ErrorCode::FrameTooSmall,
                            "segment " + std::to_string(i) +
                                " extends past the end of the frame");
    }
    SegmentDescriptor descriptor{};
    descriptor.byteOffset = headerBytes + consumed;
    descriptor.wordCount = wordCount;
    parsed.segments[static_cast<std::size_t>(i)] = descriptor;
    consumed += segmentBytes;
  }

  return parsed;
}

// Serializes a multi-segment message into a standard frame. Segment contents
// are copied into one contiguous buffer, which is the representation expected
// by parseFrame() and by remote Cap'n Proto implementations.
inline std::vector<std::uint8_t> buildFrame(
    const std::vector<std::vector<std::uint64_t>>& segments) {
  if (segments.empty()) {
    throw ValidationError(ErrorCode::BadSegmentCount,
                          "a message must contain at least one segment");
  }
  if (segments.size() > static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) + 1u) {
    throw ValidationError(ErrorCode::BadSegmentCount, "too many segments");
  }

  const std::uint64_t segmentCount = static_cast<std::uint64_t>(segments.size());
  const std::uint64_t headerRaw = 4u + 4u * segmentCount;
  const std::uint64_t headerBytes = alignToWord(headerRaw);

  std::uint64_t totalWords = 0;
  for (const auto& segment : segments) {
    if (segment.size() > static_cast<std::size_t>(0xFFFFFFFFu)) {
      throw ValidationError(ErrorCode::InvalidListSize,
                            "segment exceeds the 32-bit length field");
    }
    if (totalWords > std::numeric_limits<std::uint64_t>::max() - segment.size()) {
      throw ValidationError(ErrorCode::ArithmeticOverflow,
                            "message size overflows 64 bits");
    }
    totalWords += static_cast<std::uint64_t>(segment.size());
  }

  if (totalWords >
      (std::numeric_limits<std::uint64_t>::max() - headerBytes) / 8u) {
    throw ValidationError(ErrorCode::ArithmeticOverflow,
                          "message byte size overflows 64 bits");
  }
  const std::uint64_t totalBytes = headerBytes + totalWords * 8u;
  if (totalBytes > static_cast<std::uint64_t>(
                       std::numeric_limits<std::size_t>::max())) {
    throw ValidationError(ErrorCode::ArithmeticOverflow,
                          "message does not fit in addressable memory");
  }

  std::vector<std::uint8_t> frame(static_cast<std::size_t>(totalBytes), 0u);
  storeLE32(frame.data(),
            static_cast<std::uint32_t>(segmentCount - 1u));

  for (std::size_t i = 0; i < segments.size(); ++i) {
    const std::uint32_t wordCount =
        static_cast<std::uint32_t>(segments[i].size());
    storeLE32(frame.data() + 4u + 4u * i, wordCount);
  }

  std::uint64_t cursor = headerBytes;
  for (const auto& segment : segments) {
    for (const std::uint64_t word : segment) {
      storeLE64(frame.data() + static_cast<std::size_t>(cursor), word);
      cursor += 8u;
    }
  }

  return frame;
}

}  // namespace capnp_lite
