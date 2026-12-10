#ifndef PSDB_BYTES_H
#define PSDB_BYTES_H

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace psdb {

using ByteView = std::span<const std::byte>;
using MutableByteView = std::span<std::byte>;

[[nodiscard]] inline std::uint8_t byte_at(ByteView view, std::size_t offset) noexcept {
  return std::to_integer<std::uint8_t>(view[offset]);
}

inline bool checked_u8(ByteView view, std::size_t offset,
                       std::uint8_t& out) noexcept {
  if (offset >= view.size()) return false;
  out = byte_at(view, offset);
  return true;
}

inline bool checked_be16(ByteView view, std::size_t offset,
                         std::uint16_t& out) noexcept {
  if (offset + 2 > view.size()) return false;
  out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(byte_at(view, offset)) << 8) |
                                   byte_at(view, offset + 1));
  return true;
}

inline bool checked_be32(ByteView view, std::size_t offset,
                         std::uint32_t& out) noexcept {
  if (offset + 4 > view.size()) return false;
  out = (static_cast<std::uint32_t>(byte_at(view, offset)) << 24) |
        (static_cast<std::uint32_t>(byte_at(view, offset + 1)) << 16) |
        (static_cast<std::uint32_t>(byte_at(view, offset + 2)) << 8) |
        static_cast<std::uint32_t>(byte_at(view, offset + 3));
  return true;
}

inline bool checked_be64(ByteView view, std::size_t offset,
                         std::uint64_t& out) noexcept {
  if (offset + 8 > view.size()) return false;
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    v = (v << 8) | byte_at(view, offset + i);
  }
  out = v;
  return true;
}

[[nodiscard]] inline std::uint16_t load_be16(const std::byte* p) noexcept {
  return static_cast<std::uint16_t>(
      (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(p[0])) << 8) |
      std::to_integer<std::uint8_t>(p[1]));
}

[[nodiscard]] inline std::uint32_t load_be32(const std::byte* p) noexcept {
  return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0])) << 24) |
         (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])) << 16) |
         (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2])) << 8) |
         static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[3]));
}

[[nodiscard]] inline std::uint64_t load_be64(const std::byte* p) noexcept {
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    v = (v << 8) | std::to_integer<std::uint8_t>(p[i]);
  }
  return v;
}

inline void store_be16(std::byte* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::byte>(v >> 8);
  p[1] = static_cast<std::byte>(v & 0xFF);
}

inline void store_be32(std::byte* p, std::uint32_t v) noexcept {
  p[0] = static_cast<std::byte>(v >> 24);
  p[1] = static_cast<std::byte>((v >> 16) & 0xFF);
  p[2] = static_cast<std::byte>((v >> 8) & 0xFF);
  p[3] = static_cast<std::byte>(v & 0xFF);
}

inline void store_be64(std::byte* p, std::uint64_t v) noexcept {
  for (std::size_t i = 0; i < 8; ++i) {
    p[7 - i] = static_cast<std::byte>(v & 0xFF);
    v >>= 8;
  }
}

[[nodiscard]] inline bool checked_le32(const void* data,
                                       std::uint32_t& out) noexcept {
  const auto* p = static_cast<const std::uint8_t*>(data);
  out = static_cast<std::uint32_t>(p[0]) |
        (static_cast<std::uint32_t>(p[1]) << 8) |
        (static_cast<std::uint32_t>(p[2]) << 16) |
        (static_cast<std::uint32_t>(p[3]) << 24);
  return true;
}

}  // namespace psdb

#endif  // PSDB_BYTES_H
