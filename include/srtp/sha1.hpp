#pragma once

#include <cstddef>
#include <cstdint>

namespace srtp {

// Streaming SHA-1 (FIPS 180-4), 20-byte digest.
class Sha1 {
public:
  static constexpr std::size_t kDigestSize = 20;
  static constexpr std::size_t kBlockSize = 64;

  Sha1();

  void update(const uint8_t* data, std::size_t length);
  void finalize(uint8_t digest[kDigestSize]);

  static void hash(const uint8_t* data, std::size_t length,
                   uint8_t digest[kDigestSize]);

private:
  void processBlock(const uint8_t block[kBlockSize]);

  uint32_t state_[5];
  uint64_t bitLength_;
  uint8_t buffer_[kBlockSize];
  std::size_t bufferLength_;
  bool finalized_;
};

}  // namespace srtp
