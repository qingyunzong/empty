#include "srtp/sha1.hpp"

#include <cstring>

namespace srtp {

namespace {

inline uint32_t rotateLeft(uint32_t value, unsigned int bits) {
  return (value << bits) | (value >> (32u - bits));
}

inline uint32_t loadBe32Local(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

}  // namespace

Sha1::Sha1()
    : state_{0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u},
      bitLength_(0),
      buffer_{},
      bufferLength_(0),
      finalized_(false) {}

void Sha1::processBlock(const uint8_t block[kBlockSize]) {
  uint32_t words[80];
  for (int i = 0; i < 16; ++i) {
    words[i] = loadBe32Local(block + 4 * i);
  }
  for (int i = 16; i < 80; ++i) {
    words[i] = rotateLeft(
        words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16], 1);
  }

  uint32_t a = state_[0];
  uint32_t b = state_[1];
  uint32_t c = state_[2];
  uint32_t d = state_[3];
  uint32_t e = state_[4];

  for (int i = 0; i < 80; ++i) {
    uint32_t function;
    uint32_t constant;
    if (i < 20) {
      function = (b & c) | ((~b) & d);
      constant = 0x5A827999u;
    } else if (i < 40) {
      function = b ^ c ^ d;
      constant = 0x6ED9EBA1u;
    } else if (i < 60) {
      function = (b & c) | (b & d) | (c & d);
      constant = 0x8F1BBCDCu;
    } else {
      function = b ^ c ^ d;
      constant = 0xCA62C1D6u;
    }
    const uint32_t temp =
        rotateLeft(a, 5) + function + e + constant + words[i];
    e = d;
    d = c;
    c = rotateLeft(b, 30);
    b = a;
    a = temp;
  }

  state_[0] += a;
  state_[1] += b;
  state_[2] += c;
  state_[3] += d;
  state_[4] += e;
}

void Sha1::update(const uint8_t* data, std::size_t length) {
  if (finalized_ || length == 0) {
    return;
  }
  bitLength_ += static_cast<uint64_t>(length) * 8u;

  if (bufferLength_ != 0) {
    const std::size_t needed = kBlockSize - bufferLength_;
    const std::size_t copied = (length < needed) ? length : needed;
    std::memcpy(buffer_ + bufferLength_, data, copied);
    bufferLength_ += copied;
    data += copied;
    length -= copied;
    if (bufferLength_ == kBlockSize) {
      processBlock(buffer_);
      bufferLength_ = 0;
    }
  }

  while (length >= kBlockSize) {
    processBlock(data);
    data += kBlockSize;
    length -= kBlockSize;
  }

  if (length > 0) {
    std::memcpy(buffer_, data, length);
    bufferLength_ = length;
  }
}

void Sha1::finalize(uint8_t digest[kDigestSize]) {
  if (finalized_) {
    for (int i = 0; i < 5; ++i) {
      digest[4 * i + 0] = static_cast<uint8_t>((state_[i] >> 24) & 0xFFu);
      digest[4 * i + 1] = static_cast<uint8_t>((state_[i] >> 16) & 0xFFu);
      digest[4 * i + 2] = static_cast<uint8_t>((state_[i] >> 8) & 0xFFu);
      digest[4 * i + 3] = static_cast<uint8_t>(state_[i] & 0xFFu);
    }
    return;
  }

  const uint64_t totalBits = bitLength_;

  uint8_t finalBlock[kBlockSize];
  std::memcpy(finalBlock, buffer_, bufferLength_);
  std::size_t position = bufferLength_;
  finalBlock[position++] = 0x80;

  if (position > 56) {
    while (position < kBlockSize) {
      finalBlock[position++] = 0x00;
    }
    processBlock(finalBlock);
    uint8_t lengthBlock[kBlockSize] = {};
    for (int i = 0; i < 8; ++i) {
      lengthBlock[56 + i] =
          static_cast<uint8_t>((totalBits >> (8 * (7 - i))) & 0xFFu);
    }
    processBlock(lengthBlock);
  } else {
    while (position < 56) {
      finalBlock[position++] = 0x00;
    }
    for (int i = 0; i < 8; ++i) {
      finalBlock[56 + i] =
          static_cast<uint8_t>((totalBits >> (8 * (7 - i))) & 0xFFu);
    }
    processBlock(finalBlock);
  }

  for (int i = 0; i < 5; ++i) {
    digest[4 * i + 0] = static_cast<uint8_t>((state_[i] >> 24) & 0xFFu);
    digest[4 * i + 1] = static_cast<uint8_t>((state_[i] >> 16) & 0xFFu);
    digest[4 * i + 2] = static_cast<uint8_t>((state_[i] >> 8) & 0xFFu);
    digest[4 * i + 3] = static_cast<uint8_t>(state_[i] & 0xFFu);
  }
  finalized_ = true;
}

void Sha1::hash(const uint8_t* data, std::size_t length,
                uint8_t digest[kDigestSize]) {
  Sha1 sha;
  sha.update(data, length);
  sha.finalize(digest);
}

}  // namespace srtp
