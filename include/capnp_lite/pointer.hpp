#pragma once

#include <cstdint>

#include "error.hpp"

namespace capnp_lite {

enum class PointerKind : std::uint8_t {
  Struct = 0,
  List = 1,
  Far = 2,
  Other = 3,
};

enum class ElementSize : std::uint8_t {
  Void = 0,
  Bit = 1,
  Byte = 2,
  TwoBytes = 3,
  FourBytes = 4,
  EightBytes = 5,
  SixteenBytes = 6,
  Composite = 7,
};

struct StructPointerFields {
  std::int32_t offset;
  std::uint16_t dataWords;
  std::uint16_t pointerWords;
};

struct ListPointerFields {
  std::int32_t offset;
  ElementSize elementSize;
  std::uint32_t elementCount;
};

struct FarPointerFields {
  std::uint32_t segmentId;
  std::uint32_t wordOffset;
  bool doubleFar;
};

[[nodiscard]] inline bool isNullPointer(std::uint64_t raw) noexcept {
  return raw == 0;
}

[[nodiscard]] inline PointerKind pointerKind(std::uint64_t raw) noexcept {
  return static_cast<PointerKind>(raw & 0x3u);
}

// The offset field is bits 2..31 and is a signed 30-bit word offset measured
// from the word immediately after the pointer word.
[[nodiscard]] inline std::int32_t decodePointerOffset(std::uint64_t raw) noexcept {
  std::uint32_t value = static_cast<std::uint32_t>((raw >> 2) & 0x3FFFFFFFu);
  if ((value & 0x20000000u) != 0u) {
    value |= 0xC0000000u;
  }
  return static_cast<std::int32_t>(value);
}

[[nodiscard]] inline std::uint32_t encodePointerOffset(std::int32_t offset) {
  if (offset < -536870912 || offset > 536870911) {
    throw ValidationError(ErrorCode::PointerOffsetOutOfRange,
                          "pointer offset does not fit in 30 signed bits");
  }
  return static_cast<std::uint32_t>(offset) & 0x3FFFFFFFu;
}

// Struct pointer layout:
//   bits  0..1  kind = 0
//   bits  2..31 signed 30-bit word offset
//   bits 32..47 data section size in words
//   bits 48..63 pointer section size in words
inline std::uint64_t makeStructPointer(std::int32_t offset,
                                       std::uint16_t dataWords,
                                       std::uint16_t pointerWords) {
  const std::uint32_t encodedOffset = encodePointerOffset(offset);
  return (static_cast<std::uint64_t>(encodedOffset) << 2) |
         (static_cast<std::uint64_t>(dataWords) << 32) |
         (static_cast<std::uint64_t>(pointerWords) << 48);
}

// List pointer layout:
//   bits  0..1  kind = 1
//   bits  2..31 signed 30-bit word offset
//   bits 32..34 element size code
//   bits 35..63 element count (29 bits)
inline std::uint64_t makeListPointer(std::int32_t offset,
                                     ElementSize elementSize,
                                     std::uint32_t elementCount) {
  if (elementCount > 0x1FFFFFFFu) {
    throw ValidationError(ErrorCode::InvalidListSize,
                          "element count does not fit in 29 bits");
  }
  const std::uint32_t encodedOffset = encodePointerOffset(offset);
  const std::uint64_t sizeCode =
      static_cast<std::uint64_t>(static_cast<std::uint8_t>(elementSize));
  return (static_cast<std::uint64_t>(encodedOffset) << 2) | 0x1u |
         (sizeCode << 32) |
         (static_cast<std::uint64_t>(elementCount) << 35);
}

// Far pointer layout:
//   bits  0..1  kind = 2
//   bit   2     B: 0 = single-word landing pad, 1 = two-word landing pad
//   bits  3..31 landing-pad word offset within the target segment
//   bits 32..63 target segment id
inline std::uint64_t makeFarPointer(std::uint32_t segmentId,
                                    std::uint32_t wordOffset,
                                    bool doubleFar) {
  if (wordOffset > 0x1FFFFFFFu) {
    throw ValidationError(ErrorCode::PointerOffsetOutOfRange,
                          "far pointer landing pad offset does not fit in 29 bits");
  }
  return 0x2u | (doubleFar ? 0x4u : 0x0u) |
         (static_cast<std::uint64_t>(wordOffset) << 3) |
         (static_cast<std::uint64_t>(segmentId) << 32);
}

[[nodiscard]] inline StructPointerFields decodeStructPointer(
    std::uint64_t raw) noexcept {
  StructPointerFields fields{};
  fields.offset = decodePointerOffset(raw);
  fields.dataWords =
      static_cast<std::uint16_t>((raw >> 32) & 0xFFFFu);
  fields.pointerWords =
      static_cast<std::uint16_t>((raw >> 48) & 0xFFFFu);
  return fields;
}

[[nodiscard]] inline ListPointerFields decodeListPointer(
    std::uint64_t raw) noexcept {
  ListPointerFields fields{};
  fields.offset = decodePointerOffset(raw);
  fields.elementSize =
      static_cast<ElementSize>(static_cast<std::uint8_t>((raw >> 32) & 0x7u));
  fields.elementCount =
      static_cast<std::uint32_t>((raw >> 35) & 0x1FFFFFFFu);
  return fields;
}

[[nodiscard]] inline FarPointerFields decodeFarPointer(
    std::uint64_t raw) noexcept {
  FarPointerFields fields{};
  fields.segmentId = static_cast<std::uint32_t>(raw >> 32);
  fields.wordOffset =
      static_cast<std::uint32_t>((raw >> 3) & 0x1FFFFFFFu);
  fields.doubleFar = (raw & 0x4u) != 0u;
  return fields;
}

// Bit width of a primitive list element. Composite lists require the tag word.
[[nodiscard]] inline unsigned elementBitWidth(ElementSize size) noexcept {
  switch (size) {
    case ElementSize::Void:
      return 0;
    case ElementSize::Bit:
      return 1;
    case ElementSize::Byte:
      return 8;
    case ElementSize::TwoBytes:
      return 16;
    case ElementSize::FourBytes:
      return 32;
    case ElementSize::EightBytes:
      return 64;
    case ElementSize::SixteenBytes:
      return 128;
    case ElementSize::Composite:
      return 0;
  }
  return 0;
}

[[nodiscard]] inline const char* elementSizeName(ElementSize size) noexcept {
  switch (size) {
    case ElementSize::Void:
      return "void";
    case ElementSize::Bit:
      return "bit";
    case ElementSize::Byte:
      return "byte";
    case ElementSize::TwoBytes:
      return "two-bytes";
    case ElementSize::FourBytes:
      return "four-bytes";
    case ElementSize::EightBytes:
      return "eight-bytes";
    case ElementSize::SixteenBytes:
      return "sixteen-bytes";
    case ElementSize::Composite:
      return "composite";
  }
  return "unknown";
}

}  // namespace capnp_lite
