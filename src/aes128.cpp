#include "srtp/aes128.hpp"

#include <cstring>

namespace srtp {

namespace {

constexpr uint8_t kSBox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b,
    0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
    0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26,
    0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2,
    0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
    0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed,
    0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f,
    0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
    0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec,
    0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14,
    0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
    0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d,
    0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f,
    0x4b, 0xbd, 0x8b, 0x8a, 0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
    0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11,
    0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f,
    0xb0, 0x54, 0xbb, 0x16};

constexpr uint8_t kRoundCon[10] = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};

uint8_t galoisMultiply(uint8_t a, uint8_t b) {
  uint8_t result = 0;
  uint8_t factor = b;
  for (int bit = 0; bit < 8; ++bit) {
    if ((a & 1u) != 0) {
      result = static_cast<uint8_t>(result ^ factor);
    }
    const uint8_t highBit = static_cast<uint8_t>(factor & 0x80u);
    factor = static_cast<uint8_t>(factor << 1);
    if (highBit != 0) {
      factor = static_cast<uint8_t>(factor ^ 0x1bu);
    }
    a = static_cast<uint8_t>(a >> 1);
  }
  return result;
}

void addRoundKey(uint8_t state[16], const uint8_t roundKey[16]) {
  for (int i = 0; i < 16; ++i) {
    state[i] = static_cast<uint8_t>(state[i] ^ roundKey[i]);
  }
}

void subBytes(uint8_t state[16]) {
  for (int i = 0; i < 16; ++i) {
    state[i] = kSBox[state[i]];
  }
}

void shiftRows(uint8_t state[16]) {
  uint8_t original[16];
  std::memcpy(original, state, sizeof(original));
  // State layout: state[row + 4 * column]. Row r is cyclically shifted
  // left by r positions.
  for (int row = 0; row < 4; ++row) {
    for (int column = 0; column < 4; ++column) {
      const int sourceColumn = (column + row) % 4;
      state[row + 4 * column] = original[row + 4 * sourceColumn];
    }
  }
}

void mixColumns(uint8_t state[16]) {
  for (int column = 0; column < 4; ++column) {
    uint8_t* col = &state[4 * column];
    const uint8_t a0 = col[0];
    const uint8_t a1 = col[1];
    const uint8_t a2 = col[2];
    const uint8_t a3 = col[3];
    col[0] = static_cast<uint8_t>(galoisMultiply(a0, 0x02) ^
                                  galoisMultiply(a1, 0x03) ^ a2 ^ a3);
    col[1] = static_cast<uint8_t>(a0 ^ galoisMultiply(a1, 0x02) ^
                                  galoisMultiply(a2, 0x03) ^ a3);
    col[2] = static_cast<uint8_t>(a0 ^ a1 ^ galoisMultiply(a2, 0x02) ^
                                  galoisMultiply(a3, 0x03));
    col[3] = static_cast<uint8_t>(galoisMultiply(a0, 0x03) ^ a1 ^ a2 ^
                                  galoisMultiply(a3, 0x02));
  }
}

void incrementCounter(uint8_t counter[16]) {
  for (int i = 15; i >= 0; --i) {
    counter[i] = static_cast<uint8_t>(counter[i] + 1u);
    if (counter[i] != 0) {
      break;
    }
  }
}

}  // namespace

Aes128::Aes128(const uint8_t key[kKeySize]) {
  std::memcpy(roundKeys_, key, kKeySize);
  for (int word = 4; word < 44; ++word) {
    uint8_t temp[4] = {roundKeys_[4 * (word - 1) + 0],
                       roundKeys_[4 * (word - 1) + 1],
                       roundKeys_[4 * (word - 1) + 2],
                       roundKeys_[4 * (word - 1) + 3]};
    if (word % 4 == 0) {
      const uint8_t rotated = temp[0];
      temp[0] = temp[1];
      temp[1] = temp[2];
      temp[2] = temp[3];
      temp[3] = rotated;
      for (int i = 0; i < 4; ++i) {
        temp[i] = kSBox[temp[i]];
      }
      temp[0] = static_cast<uint8_t>(temp[0] ^ kRoundCon[word / 4 - 1]);
    }
    for (int i = 0; i < 4; ++i) {
      roundKeys_[4 * word + i] =
          static_cast<uint8_t>(roundKeys_[4 * (word - 4) + i] ^ temp[i]);
    }
  }
}

void Aes128::encryptBlock(const uint8_t input[kBlockSize],
                          uint8_t output[kBlockSize]) const {
  uint8_t state[16];
  std::memcpy(state, input, kBlockSize);

  addRoundKey(state, &roundKeys_[0]);
  for (int round = 1; round <= 9; ++round) {
    subBytes(state);
    shiftRows(state);
    mixColumns(state);
    addRoundKey(state, &roundKeys_[16 * round]);
  }
  subBytes(state);
  shiftRows(state);
  addRoundKey(state, &roundKeys_[16 * 10]);

  std::memcpy(output, state, kBlockSize);
}

void aes128CtrKeystream(const uint8_t key[Aes128::kKeySize],
                       const uint8_t initialCounter[Aes128::kBlockSize],
                       uint8_t* output, std::size_t length) {
  Aes128 cipher(key);
  uint8_t counter[16];
  std::memcpy(counter, initialCounter, sizeof(counter));
  std::size_t offset = 0;
  while (offset < length) {
    uint8_t block[Aes128::kBlockSize];
    cipher.encryptBlock(counter, block);
    const std::size_t take =
        (length - offset >= Aes128::kBlockSize) ? Aes128::kBlockSize
                                               : (length - offset);
    std::memcpy(output + offset, block, take);
    offset += take;
    if (offset < length) {
      incrementCounter(counter);
    }
  }
}

void aes128CtrXor(const uint8_t key[Aes128::kKeySize],
                  const uint8_t initialCounter[Aes128::kBlockSize],
                  const uint8_t* input, std::size_t length, uint8_t* output) {
  Aes128 cipher(key);
  uint8_t counter[16];
  std::memcpy(counter, initialCounter, sizeof(counter));
  std::size_t offset = 0;
  while (offset < length) {
    uint8_t keystream[Aes128::kBlockSize];
    cipher.encryptBlock(counter, keystream);
    std::size_t blockLength = length - offset;
    if (blockLength > Aes128::kBlockSize) {
      blockLength = Aes128::kBlockSize;
    }
    for (std::size_t i = 0; i < blockLength; ++i) {
      output[offset + i] =
          static_cast<uint8_t>(input[offset + i] ^ keystream[i]);
    }
    offset += blockLength;
    if (offset < length) {
      incrementCounter(counter);
    }
  }
}

}  // namespace srtp
