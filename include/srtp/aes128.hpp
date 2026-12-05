#pragma once

#include <cstddef>
#include <cstdint>

namespace srtp {

// Minimal AES-128 block cipher (FIPS-197), encryption direction only.
// SRTP AES-CM/CTR and the RFC 3711 PRF only ever invoke the AES encrypt
// primitive, so no decryption path is needed.
class Aes128 {
public:
  static constexpr std::size_t kKeySize = 16;
  static constexpr std::size_t kBlockSize = 16;

  explicit Aes128(const uint8_t key[kKeySize]);

  // Encrypts one 16-byte block. Input and output may alias.
  void encryptBlock(const uint8_t input[kBlockSize], uint8_t output[kBlockSize]) const;

private:
  uint8_t roundKeys_[176];  // 11 round keys * 16 bytes
};

// AES-128 counter-mode XOR stream. The initial 16-byte counter block is
// supplied by the caller; each subsequent block increments the full
// 128-bit big-endian counter by one (RFC 3711 Section 4.1.1 / 4.3.3).
// input and output may alias each other.
void aes128CtrXor(const uint8_t key[Aes128::kKeySize],
                  const uint8_t initialCounter[Aes128::kBlockSize],
                  const uint8_t* input, std::size_t length, uint8_t* output);

// Generates exactly length bytes of AES-CTR keystream into output.
void aes128CtrKeystream(const uint8_t key[Aes128::kKeySize],
                       const uint8_t initialCounter[Aes128::kBlockSize],
                       uint8_t* output, std::size_t length);

}  // namespace srtp
