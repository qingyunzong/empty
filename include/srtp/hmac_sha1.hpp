#pragma once

#include <cstddef>
#include <cstdint>

#include "srtp/sha1.hpp"

namespace srtp {

// HMAC-SHA1 (RFC 2104), producing the full 20-byte MAC. SRTP truncates the
// leftmost tagLength bytes (4 or 10 for the default suites).
class HmacSha1 {
public:
  static constexpr std::size_t kDigestSize = Sha1::kDigestSize;  // 20
  static constexpr std::size_t kBlockSize = Sha1::kBlockSize;    // 64

  HmacSha1(const uint8_t* key, std::size_t keyLength);

  void update(const uint8_t* data, std::size_t length);
  void finalize(uint8_t mac[kDigestSize]);

  static void compute(const uint8_t* key, std::size_t keyLength,
                     const uint8_t* message, std::size_t messageLength,
                     uint8_t mac[kDigestSize]);

private:
  Sha1 innerHash_;
  Sha1 outerHash_;
};

}  // namespace srtp
