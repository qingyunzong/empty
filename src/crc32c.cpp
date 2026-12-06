#include "titan/crc32c.h"

#include <array>
#include <cstdint>
#include <cstring>

#if defined(__x86_64__) && defined(__GNUC__)
#include <nmmintrin.h>
#endif

namespace titan {
namespace {

uint32_t TableUpdate(uint32_t crc, const unsigned char* data, std::size_t length) {
  static const std::array<uint32_t, 256> table = []() {
    std::array<uint32_t, 256> generated{};
    for (uint32_t i = 0; i < 256U; ++i) {
      uint32_t current = i;
      for (int bit = 0; bit < 8; ++bit) {
        current = (current & 1U) != 0
                      ? (0x82F63B78U ^ (current >> 1))
                      : (current >> 1);
      }
      generated[i] = current;
    }
    return generated;
  }();

  while (length > 0) {
    crc = table[(crc ^ static_cast<uint32_t>(*data)) & 0xFFU] ^ (crc >> 8);
    ++data;
    --length;
  }
  return crc;
}

#if defined(__x86_64__) && defined(__GNUC__)
__attribute__((target("sse4.2")))
uint32_t HardwareUpdate(uint32_t crc, const unsigned char* data,
                        std::size_t length) {
  while (length >= 8U) {
    uint64_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    crc = static_cast<uint32_t>(
        _mm_crc32_u64(crc, static_cast<unsigned long long>(word)));
    data += 8;
    length -= 8U;
  }
  while (length > 0) {
    crc = _mm_crc32_u8(crc, static_cast<unsigned int>(*data));
    ++data;
    --length;
  }
  return crc;
}

bool HardwareAvailable() {
  static const bool available = []() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("sse4.2") != 0;
  }();
  return available;
}
#endif

uint32_t UpdateImpl(uint32_t crc, const void* data, std::size_t length) {
  const auto* bytes = static_cast<const unsigned char*>(data);
#if defined(__x86_64__) && defined(__GNUC__)
  if (HardwareAvailable()) {
    return HardwareUpdate(crc, bytes, length);
  }
#endif
  return TableUpdate(crc, bytes, length);
}

}  // namespace

uint32_t Crc32C::Compute(const void* data, std::size_t length) {
  return UpdateImpl(0xFFFFFFFFU, data, length) ^ 0xFFFFFFFFU;
}

void Crc32C::Hasher::Update(const void* data, std::size_t length) {
  state_ = UpdateImpl(state_, data, length);
}

uint32_t Crc32C::Hasher::Final() const {
  return state_ ^ 0xFFFFFFFFU;
}

}  // namespace titan
