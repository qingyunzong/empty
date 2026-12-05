#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace capnp_lite {

// Reads a little-endian 32-bit integer from an arbitrarily aligned address.
inline std::uint32_t loadLE32(const std::uint8_t* data) noexcept {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  std::uint32_t value = 0;
  std::memcpy(&value, data, sizeof(value));
  return value;
#else
  std::uint32_t value = 0;
  for (unsigned i = 0; i < 4; ++i) {
    value |= static_cast<std::uint32_t>(data[i]) << (8u * i);
  }
  return value;
#endif
}

inline void storeLE32(std::uint8_t* data, std::uint32_t value) noexcept {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  std::memcpy(data, &value, sizeof(value));
#else
  for (unsigned i = 0; i < 4; ++i) {
    data[i] = static_cast<std::uint8_t>((value >> (8u * i)) & 0xFFu);
  }
#endif
}

// Reads a little-endian 64-bit word from an arbitrarily aligned address.
inline std::uint64_t loadLE64(const std::uint8_t* data) noexcept {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  std::uint64_t value = 0;
  std::memcpy(&value, data, sizeof(value));
  return value;
#else
  std::uint64_t value = 0;
  for (unsigned i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(data[i]) << (8u * i);
  }
  return value;
#endif
}

inline void storeLE64(std::uint8_t* data, std::uint64_t value) noexcept {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  std::memcpy(data, &value, sizeof(value));
#else
  for (unsigned i = 0; i < 8; ++i) {
    data[i] = static_cast<std::uint8_t>((value >> (8u * i)) & 0xFFu);
  }
#endif
}

// Returns a mask with the low `bits` bits set. `bits` must be <= 64.
[[nodiscard]] inline std::uint64_t maskBits(unsigned bits) noexcept {
  if (bits >= 64u) {
    return ~std::uint64_t{0};
  }
  return (std::uint64_t{1} << bits) - 1u;
}

// Sign-extends a `bits`-wide two's-complement value to 64 bits.
[[nodiscard]] inline std::int64_t signExtend(std::uint64_t value,
                                             unsigned bits) noexcept {
  if (bits >= 64u) {
    return static_cast<std::int64_t>(value);
  }
  if (bits == 0u) {
    return 0;
  }
  const std::uint64_t mask = maskBits(bits);
  value &= mask;
  const std::uint64_t signBit = std::uint64_t{1} << (bits - 1u);
  if ((value & signBit) != 0u) {
    value |= ~mask;
  }
  return static_cast<std::int64_t>(value);
}

}  // namespace capnp_lite
