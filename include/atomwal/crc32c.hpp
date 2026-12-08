#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#include <type_traits>

#if defined(__x86_64__) || defined(_M_X64)
#include <nmmintrin.h>
#endif

namespace atomwal {

// CRC-32C (Castagnoli, polynomial 0x82F63B78 reflected).
// Used independently for the fixed header segment and the variable payload
// segment of every WriteBatch record ("dual-segment checksum").
namespace crc32c_detail {

constexpr std::uint32_t kPolynomial = 0x82F63B78u;
constexpr std::uint32_t kInitXor = 0xFFFFFFFFu;

constexpr std::uint32_t table_entry(std::uint32_t index) {
  std::uint32_t crc = index;
  for (int bit = 0; bit < 8; ++bit) {
    crc = (crc & 1u) != 0 ? (crc >> 1) ^ kPolynomial : (crc >> 1);
  }
  return crc;
}

template <std::size_t... Indices>
constexpr std::array<std::uint32_t, 256> make_table(std::index_sequence<Indices...>) {
  return {table_entry(static_cast<std::uint32_t>(Indices))...};
}

inline constexpr std::array<std::uint32_t, 256> kTable =
    make_table(std::make_index_sequence<256>{});

// Raw reflected CRC state (no final xor); exposed for streaming callers.
inline std::uint32_t update_sw(std::uint32_t crc, const std::uint8_t* data,
                              std::size_t length) noexcept {
  for (std::size_t i = 0; i < length; ++i) {
    crc = kTable[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
  }
  return crc;
}

inline std::uint32_t finish(std::uint32_t raw_crc) noexcept {
  return raw_crc ^ kInitXor;
}

#if defined(__x86_64__) || defined(_M_X64)

// Function-level target attribute keeps the translation unit portable while
// allowing runtime dispatch to the SSE4.2 CRC instruction when available.
__attribute__((target("sse4.2")))
inline std::uint32_t crc32c_hw(const std::uint8_t* data, std::size_t length) noexcept {
  std::uint32_t crc = kInitXor;

  while (length >= 8) {
    std::uint64_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    crc = static_cast<std::uint32_t>(_mm_crc32_u64(crc, word));
    data += 8;
    length -= 8;
  }
  while (length >= 4) {
    std::uint32_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    crc = _mm_crc32_u32(crc, word);
    data += 4;
    length -= 4;
  }
  while (length > 0) {
    crc = _mm_crc32_u8(crc, *data);
    ++data;
    --length;
  }
  return finish(crc);
}

inline bool hardware_available() noexcept {
  static const bool available = []() noexcept -> bool {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_cpu_init();
    return __builtin_cpu_supports("sse4.2") != 0;
#else
    return false;
#endif
  }();
  return available;
}

#endif  // x86-64

}  // namespace crc32c_detail

// One-shot standard CRC-32C of a byte range. The check value of
// "123456789" is 0xE3069283 (verified by the format tests).
[[nodiscard]] inline std::uint32_t crc32c(const void* data, std::size_t length) noexcept {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
#if defined(__x86_64__) || defined(_M_X64)
  if (crc32c_detail::hardware_available()) {
    return crc32c_detail::crc32c_hw(bytes, length);
  }
#endif
  return crc32c_detail::finish(
      crc32c_detail::update_sw(crc32c_detail::kInitXor, bytes, length));
}

[[nodiscard]] inline std::uint32_t crc32c(const std::vector<std::uint8_t>& bytes) noexcept {
  return crc32c(bytes.data(), bytes.size());
}

}  // namespace atomwal
