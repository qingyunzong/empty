#include "crc32.hpp"

namespace metric_downsample::crc32 {

namespace {

constexpr std::uint32_t kPolynomial = 0xEDB88320U;

std::uint32_t table[256];
bool table_initialized = false;

void initialize_table() {
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t value = i;
    for (int bit = 0; bit < 8; ++bit) {
      value = (value & 1U) != 0 ? (kPolynomial ^ (value >> 1)) : (value >> 1);
    }
    table[i] = value;
  }
  table_initialized = true;
}

}  // namespace

std::uint32_t update(std::uint32_t crc, const void* data, std::size_t size) {
  if (!table_initialized) {
    initialize_table();
  }
  const auto* bytes = static_cast<const unsigned char*>(data);
  for (std::size_t i = 0; i < size; ++i) {
    crc = table[(crc ^ bytes[i]) & 0xFFU] ^ (crc >> 8);
  }
  return crc;
}

std::uint32_t compute(const void* data, std::size_t size) {
  return update(0xFFFFFFFFU, data, size) ^ 0xFFFFFFFFU;
}

}  // namespace metric_downsample::crc32
