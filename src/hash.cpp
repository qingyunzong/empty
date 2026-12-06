#include "dht/hash.hpp"

#include <array>

namespace dht {
namespace {

constexpr std::uint32_t kIv = 0x6A09E667U;

// Round mixing constants (derived from the golden ratio).
constexpr std::array<std::uint32_t, 16> kRoundC = {
    0x9E3779B9U, 0x3C6EF373U, 0xDAA66D2DU, 0x78DDE6E7U, 0x171560A1U,
    0xB54CDA5BU, 0x53845415U, 0xF1BBCDD0U, 0x8FF3478AU, 0x2E2AC144U,
    0xCC623B00U, 0x6A99B4BAU, 0x08D12E74U, 0xA708A82FU, 0x454021E9U,
    0xE3779BA3U};

std::uint16_t rotl16(std::uint16_t value, unsigned shift) noexcept {
  const unsigned amount = shift % 16U;
  if (amount == 0U) {
    return value;
  }
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(value << amount) |
      static_cast<std::uint16_t>(value >> (16U - amount)));
}

// Keyed 32-bit Feistel block cipher used as the Davies-Meyer compression
// primitive. Both key and block are 32 bits, which keeps the whole hash on
// the DHT 32-bit ring without pulling in any external crypto dependency.
std::uint32_t feistel32(std::uint32_t block, std::uint32_t key) noexcept {
  std::uint16_t left = static_cast<std::uint16_t>(block >> 16);
  std::uint16_t right = static_cast<std::uint16_t>(block & 0xFFFFU);
  for (std::uint32_t round = 0U; round < kRoundC.size(); ++round) {
    const std::uint32_t mix =
        static_cast<std::uint32_t>(right) ^
        static_cast<std::uint32_t>(key ^ kRoundC[round]);
    std::uint16_t f =
        static_cast<std::uint16_t>(rotl16(right, static_cast<unsigned>(
                                                     3U + (round % 7U))) ^
                                   static_cast<std::uint16_t>(mix & 0xFFFFU));
    f = static_cast<std::uint16_t>(
        f ^ static_cast<std::uint16_t>((mix >> 16) & 0xFFFFU));
    const std::uint16_t next_left =
        static_cast<std::uint16_t>(right ^ f);
    right = left;
    left = next_left;
  }
  return (static_cast<std::uint32_t>(left) << 16) |
         static_cast<std::uint32_t>(right);
}

// Davies-Meyer feed-forward: H = E_key(H) XOR H.
std::uint32_t davies_meyer(std::uint32_t state, std::uint32_t message) noexcept {
  return feistel32(state, message) ^ state;
}

}  // namespace

std::uint32_t hash_name(std::string_view name) noexcept {
  std::uint32_t state = kIv;

  // Process the name in little-endian 32-bit blocks; zero-pad the tail.
  std::size_t index = 0;
  while (index + 4U <= name.size()) {
    std::uint32_t block = 0U;
    for (std::size_t byte = 0U; byte < 4U; ++byte) {
      block |= static_cast<std::uint32_t>(
                   static_cast<unsigned char>(name[index + byte]))
               << (8U * byte);
    }
    state = davies_meyer(state, block);
    index += 4U;
  }

  std::uint32_t tail = 0U;
  std::uint32_t shift = 0U;
  while (index < name.size()) {
    tail |= static_cast<std::uint32_t>(
                static_cast<unsigned char>(name[index]))
            << shift;
    shift += 8U;
    ++index;
  }
  state = davies_meyer(state, tail);

  // Length finalization block (domain separation + collision hardening).
  state = davies_meyer(state, static_cast<std::uint32_t>(name.size()));
  return state;
}

std::string to_hex(std::uint32_t value) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string result(8U, '0');
  for (int digit = 7; digit >= 0; --digit) {
    result[static_cast<std::size_t>(digit)] = kDigits[value & 0xFU];
    value >>= 4;
  }
  return result;
}

}  // namespace dht
