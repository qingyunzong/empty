#ifndef OBJVERIFY_BOUNDED_READER_HPP
#define OBJVERIFY_BOUNDED_READER_HPP

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include "objverify/object_verifier.hpp"

namespace objverify::detail {

// A half-open byte interval [offset, offset + size).
struct Region {
  std::uint64_t offset = 0;
  std::uint64_t size = 0;

  [[nodiscard]] std::uint64_t end() const noexcept { return offset + size; }
};

// True when a and b share at least one byte.  Empty regions never overlap.
[[nodiscard]] inline bool overlaps(const Region& a, const Region& b) noexcept {
  if (a.size == 0 || b.size == 0) {
    return false;
  }
  return a.offset < b.end() && b.offset < a.end();
}

// Bounds-checked, alignment-free decoder over an immutable byte span.
// All accessors fail closed: an out-of-range read returns false and records
// the offending offset instead of performing any arithmetic on image bytes.
class BoundedReader {
public:
  BoundedReader(std::span<const std::uint8_t> image,
                Endianness endianness) noexcept
      : image_(image), endianness_(endianness) {}

  [[nodiscard]] std::uint64_t size() const noexcept { return image_.size(); }
  [[nodiscard]] Endianness endianness() const noexcept {
    return endianness_;
  }

  // Whole-region containment check used for every declared table/section.
  [[nodiscard]] bool
  contains(const Region& region,
           std::size_t* failing_offset = nullptr) const noexcept {
    if (region.size == 0) {
      return true;
    }
    if (region.offset > image_.size() ||
        region.size > static_cast<std::uint64_t>(image_.size()) ||
        region.end() > image_.size()) {
      if (failing_offset != nullptr) {
        *failing_offset = saturate(region.offset);
      }
      return false;
    }
    return true;
  }

  [[nodiscard]] bool byte_at(std::uint64_t offset,
                             std::uint8_t& value) const noexcept {
    if (offset >= image_.size()) {
      return false;
    }
    value = image_[static_cast<std::size_t>(offset)];
    return true;
  }

  [[nodiscard]] bool u16(std::uint64_t offset,
                         std::uint16_t& value) const noexcept {
    std::uint8_t bytes[2];
    if (!fetch(offset, bytes, sizeof(bytes))) {
      return false;
    }
    value = endianness_ == Endianness::Little
                ? static_cast<std::uint16_t>(bytes[0] |
                                             (bytes[1] << 8))
                : static_cast<std::uint16_t>((bytes[0] << 8) | bytes[1]);
    return true;
  }

  [[nodiscard]] bool i16(std::uint64_t offset,
                         std::int16_t& value) const noexcept {
    std::uint16_t raw;
    if (!u16(offset, raw)) {
      return false;
    }
    value = static_cast<std::int16_t>(raw);
    return true;
  }

  [[nodiscard]] bool u32(std::uint64_t offset,
                         std::uint32_t& value) const noexcept {
    std::uint8_t bytes[4];
    if (!fetch(offset, bytes, sizeof(bytes))) {
      return false;
    }
    if (endianness_ == Endianness::Little) {
      value = static_cast<std::uint32_t>(bytes[0]) |
              (static_cast<std::uint32_t>(bytes[1]) << 8) |
              (static_cast<std::uint32_t>(bytes[2]) << 16) |
              (static_cast<std::uint32_t>(bytes[3]) << 24);
    } else {
      value = (static_cast<std::uint32_t>(bytes[0]) << 24) |
              (static_cast<std::uint32_t>(bytes[1]) << 16) |
              (static_cast<std::uint32_t>(bytes[2]) << 8) |
              static_cast<std::uint32_t>(bytes[3]);
    }
    return true;
  }

  [[nodiscard]] bool i32(std::uint64_t offset,
                         std::int32_t& value) const noexcept {
    std::uint32_t raw;
    if (!u32(offset, raw)) {
      return false;
    }
    value = static_cast<std::int32_t>(raw);
    return true;
  }

  [[nodiscard]] bool u64(std::uint64_t offset,
                         std::uint64_t& value) const noexcept {
    std::uint8_t bytes[8];
    if (!fetch(offset, bytes, sizeof(bytes))) {
      return false;
    }
    std::uint64_t result = 0;
    if (endianness_ == Endianness::Little) {
      for (std::size_t index = 0; index < 8; ++index) {
        result |= static_cast<std::uint64_t>(bytes[index]) << (8 * index);
      }
    } else {
      for (std::size_t index = 0; index < 8; ++index) {
        result = (result << 8) | bytes[index];
      }
    }
    value = result;
    return true;
  }

  // NUL-terminated string scan inside an enclosing region.  Returns false
  // without reading past the region if no terminator is present.
  [[nodiscard]] bool has_nul_terminator(Region enclosing,
                                        std::uint64_t string_offset,
                                        std::size_t* failing_offset) const
      noexcept {
    if (string_offset < enclosing.offset ||
        string_offset >= enclosing.end()) {
      if (failing_offset != nullptr) {
        *failing_offset = saturate(string_offset);
      }
      return false;
    }
    for (std::uint64_t cursor = string_offset; cursor < enclosing.end();
         ++cursor) {
      std::uint8_t value;
      if (!byte_at(cursor, value)) {
        if (failing_offset != nullptr) {
          *failing_offset = saturate(cursor);
        }
        return false;
      }
      if (value == 0) {
        return true;
      }
    }
    if (failing_offset != nullptr) {
      *failing_offset = saturate(enclosing.end());
    }
    return false;
  }

  [[nodiscard]] static std::size_t
  saturate(std::uint64_t value) noexcept {
    return value > std::numeric_limits<std::size_t>::max()
               ? std::numeric_limits<std::size_t>::max()
               : static_cast<std::size_t>(value);
  }

private:
  [[nodiscard]] bool fetch(std::uint64_t offset,
                           std::uint8_t* destination,
                           std::size_t count) const noexcept {
    if (offset > image_.size() || count > image_.size() - offset) {
      return false;
    }
    for (std::size_t index = 0; index < count; ++index) {
      destination[index] = image_[static_cast<std::size_t>(offset + index)];
    }
    return true;
  }

  std::span<const std::uint8_t> image_;
  Endianness endianness_;
};

}  // namespace objverify::detail

#endif  // OBJVERIFY_BOUNDED_READER_HPP
