#pragma once

#include <cstdint>

namespace titan::coding {

inline void PutFixed16LE(char* destination, uint16_t value) {
  destination[0] = static_cast<char>(static_cast<unsigned>(value) & 0xFFU);
  destination[1] =
      static_cast<char>((static_cast<unsigned>(value) >> 8) & 0xFFU);
}

inline void PutFixed32LE(char* destination, uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    destination[i] =
        static_cast<char>((value >> static_cast<unsigned>(8 * i)) & 0xFFU);
  }
}

inline void PutFixed64LE(char* destination, uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    destination[i] =
        static_cast<char>((value >> static_cast<unsigned>(8 * i)) & 0xFFU);
  }
}

inline uint16_t GetFixed16LE(const char* source) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(source);
  return static_cast<uint16_t>(static_cast<uint16_t>(bytes[0]) |
                               (static_cast<uint16_t>(bytes[1]) << 8));
}

inline uint32_t GetFixed32LE(const char* source) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(source);
  uint32_t value = 0;
  for (int i = 0; i < 4; ++i) {
    value |= static_cast<uint32_t>(bytes[i]) << static_cast<unsigned>(8 * i);
  }
  return value;
}

inline uint64_t GetFixed64LE(const char* source) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(source);
  uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<uint64_t>(bytes[i]) << static_cast<unsigned>(8 * i);
  }
  return value;
}

}  // namespace titan::coding
