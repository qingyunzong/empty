// SPDX-License-Identifier: MIT
//
// Self-contained RFC 1321 MD5 implementation. MD5 is used here only for the
// TACACS+ (RFC 8907) protocol's mandatory pseudo-random pad construction; it
// is not exposed as a general-purpose security primitive.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace tacacspp::detail {

class Md5 {
 public:
  Md5() { reset(); }

  void reset() noexcept {
    state_ = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    bit_count_ = 0;
    buffered_ = 0;
  }

  void update(std::span<const std::uint8_t> data) noexcept {
    bit_count_ += static_cast<std::uint64_t>(data.size()) * 8u;

    for (std::uint8_t octet : data) {
      buffer_[buffered_++] = octet;
      if (buffered_ == block_size_) {
        transform(std::span<const std::uint8_t>(buffer_.data(), block_size_));
        buffered_ = 0;
      }
    }
  }

  std::array<std::uint8_t, 16> finish() noexcept {
    const std::uint64_t bits = bit_count_;

    // Padding: 0x80, then zero octets until the message length reaches
    // 56 mod 64, then the 64-bit little-endian original bit length.
    static constexpr std::uint8_t zero_padding[block_size_] = {};
    const std::size_t tail = buffered_;
    const std::size_t pad_len =
        tail < 56 ? 56 - tail : block_size_ + 56 - tail;
    update(std::span<const std::uint8_t>(padding_marker_, 1));
    update(std::span<const std::uint8_t>(zero_padding, pad_len - 1));

    std::array<std::uint8_t, 8> length_octets{};
    for (std::size_t i = 0; i < 8; ++i) {
      length_octets[i] = static_cast<std::uint8_t>(bits >> (8 * i));
    }
    update(length_octets);

    std::array<std::uint8_t, 16> digest{};
    for (std::size_t i = 0; i < 4; ++i) {
      for (std::size_t j = 0; j < 4; ++j) {
        digest[i * 4 + j] =
            static_cast<std::uint8_t>(state_[i] >> (8 * j));
      }
    }
    return digest;
  }

  static std::array<std::uint8_t, 16> hash(
      std::span<const std::uint8_t> data) noexcept {
    Md5 md5;
    md5.update(data);
    return md5.finish();
  }

 private:
 static constexpr std::size_t block_size_ = 64;
  static constexpr std::uint8_t padding_marker_[1] = {0x80};

  static std::uint32_t rotl(std::uint32_t x, std::uint32_t n) noexcept {
    return (x << n) | (x >> (32 - n));
  }

  static std::uint32_t load_le32(
      std::span<const std::uint8_t> block, std::size_t word) noexcept {
    const std::size_t base = word * 4;
    return static_cast<std::uint32_t>(block[base]) |
           (static_cast<std::uint32_t>(block[base + 1]) << 8) |
           (static_cast<std::uint32_t>(block[base + 2]) << 16) |
           (static_cast<std::uint32_t>(block[base + 3]) << 24);
  }

  void transform(std::span<const std::uint8_t> block) noexcept {
    std::uint32_t a = state_[0];
    std::uint32_t b = state_[1];
    std::uint32_t c = state_[2];
    std::uint32_t d = state_[3];
    std::array<std::uint32_t, 16> x{};
    for (std::size_t i = 0; i < 16; ++i) {
      x[i] = load_le32(block, i);
    }

    static constexpr std::uint32_t k[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
        0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
        0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
        0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
        0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
        0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};

    static constexpr std::uint8_t s[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

    for (std::uint32_t i = 0; i < 64; ++i) {
      std::uint32_t f = 0;
      std::uint32_t g = 0;
      if (i < 16) {
        f = (b & c) | (~b & d);
        g = i;
      } else if (i < 32) {
        f = (d & b) | (~d & c);
        g = (5 * i + 1) % 16;
      } else if (i < 48) {
        f = b ^ c ^ d;
        g = (3 * i + 5) % 16;
      } else {
        f = c ^ (b | ~d);
        g = (7 * i) % 16;
      }
      const std::uint32_t temp = d;
      d = c;
      c = b;
      b = b + rotl((a + f + k[i] + x[g]), s[i]);
      a = temp;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
  }

  std::array<std::uint32_t, 4> state_{};
  // Two blocks of headroom so padding plus the 8-octet length always fit.
  std::array<std::uint8_t, block_size_ * 2> buffer_{};
  std::size_t buffered_ = 0;
  std::uint64_t bit_count_ = 0;
};

}  // namespace tacacspp::detail
