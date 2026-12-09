#ifndef OBJVERIFY_TEST_BUILDER_HPP
#define OBJVERIFY_TEST_BUILDER_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

#include "objverify/object_verifier.hpp"

namespace objverify::test {

// Mutable byte image with endian-aware, bounds-checked writers.  Used to
// synthesize both well-formed and deliberately malformed containers.
class ImageBuilder {
 public:
  explicit ImageBuilder(Endianness endianness,
                        std::size_t capacity = 4096)
      : endianness_(endianness), bytes_(capacity, 0) {}

  void ensure(std::size_t offset, std::size_t count) {
    if (offset > bytes_.size() || count > bytes_.size() - offset) {
      bytes_.resize(offset + count, 0);
    }
  }

  void write_u8(std::size_t offset, std::uint8_t value) {
    ensure(offset, 1);
    bytes_[offset] = value;
  }

  void write_u16(std::size_t offset, std::uint16_t value) {
    ensure(offset, 2);
    if (endianness_ == Endianness::Little) {
      bytes_[offset] = static_cast<std::uint8_t>(value);
      bytes_[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    } else {
      bytes_[offset] = static_cast<std::uint8_t>(value >> 8);
      bytes_[offset + 1] = static_cast<std::uint8_t>(value);
    }
  }

  void write_i16(std::size_t offset, std::int16_t value) {
    write_u16(offset, static_cast<std::uint16_t>(value));
  }

  void write_u32(std::size_t offset, std::uint32_t value) {
    ensure(offset, 4);
    for (std::size_t index = 0; index < 4; ++index) {
      const std::size_t shift =
          endianness_ == Endianness::Little ? 8 * index : 24 - 8 * index;
      bytes_[offset + index] = static_cast<std::uint8_t>(value >> shift);
    }
  }

  void write_i32(std::size_t offset, std::int32_t value) {
    write_u32(offset, static_cast<std::uint32_t>(value));
  }

  void write_u64(std::size_t offset, std::uint64_t value) {
    ensure(offset, 8);
    for (std::size_t index = 0; index < 8; ++index) {
      const std::size_t shift =
          endianness_ == Endianness::Little ? 8 * index : 56 - 8 * index;
      bytes_[offset + index] = static_cast<std::uint8_t>(value >> shift);
    }
  }

  void write_bytes(std::size_t offset, const std::vector<std::uint8_t>& data) {
    ensure(offset, data.size());
    std::copy(data.begin(), data.end(), bytes_.begin() +
                                            static_cast<std::ptrdiff_t>(offset));
  }

  void write_inline_name(std::size_t offset, const char* name) {
    std::size_t index = 0;
    while (name[index] != '\0' && index < 8) {
      write_u8(offset + index, static_cast<std::uint8_t>(name[index]));
      ++index;
    }
    if (index >= 8) {
      throw std::runtime_error("inline name exceeds 8 bytes");
    }
    for (; index < 8; ++index) {
      write_u8(offset + index, 0);
    }
  }

  void truncate(std::size_t size) { bytes_.resize(size); }

  [[nodiscard]] std::span<const std::uint8_t> span() const {
    return std::span<const std::uint8_t>(bytes_.data(), bytes_.size());
  }

  [[nodiscard]] std::vector<std::uint8_t>& mutable_bytes() noexcept {
    return bytes_;
  }

  [[nodiscard]] Endianness endianness() const noexcept {
    return endianness_;
  }

 private:
  Endianness endianness_;
  std::vector<std::uint8_t> bytes_;
};

}  // namespace objverify::test

#endif  // OBJVERIFY_TEST_BUILDER_HPP
