#include "srtp/hmac_sha1.hpp"

#include <cstring>

namespace srtp {

HmacSha1::HmacSha1(const uint8_t* key, std::size_t keyLength) {
  uint8_t paddedKey[kBlockSize] = {};
  if (keyLength <= kBlockSize) {
    std::memcpy(paddedKey, key, keyLength);
  } else {
    Sha1::hash(key, keyLength, paddedKey);
  }

  uint8_t innerPad[kBlockSize];
  uint8_t outerPad[kBlockSize];
  for (std::size_t i = 0; i < kBlockSize; ++i) {
    innerPad[i] = static_cast<uint8_t>(paddedKey[i] ^ 0x36u);
    outerPad[i] = static_cast<uint8_t>(paddedKey[i] ^ 0x5cu);
  }
  innerHash_.update(innerPad, kBlockSize);
  outerHash_.update(outerPad, kBlockSize);
}

void HmacSha1::update(const uint8_t* data, std::size_t length) {
  innerHash_.update(data, length);
}

void HmacSha1::finalize(uint8_t mac[kDigestSize]) {
  uint8_t innerDigest[Sha1::kDigestSize];
  innerHash_.finalize(innerDigest);
  outerHash_.update(innerDigest, sizeof(innerDigest));
  outerHash_.finalize(mac);
}

void HmacSha1::compute(const uint8_t* key, std::size_t keyLength,
                      const uint8_t* message, std::size_t messageLength,
                      uint8_t mac[kDigestSize]) {
  HmacSha1 hmac(key, keyLength);
  hmac.update(message, messageLength);
  hmac.finalize(mac);
}

}  // namespace srtp
