#include "lve/crc32.hpp"

namespace lve {
namespace {

std::uint32_t crc_table[256];

const bool crc_table_initialized = [] {
  for (std::uint32_t index = 0; index < 256; ++index) {
    std::uint32_t value = index;
    for (int bit = 0; bit < 8; ++bit) {
      value = (value & 1U) != 0 ? (0xEDB88320U ^ (value >> 1)) : (value >> 1);
    }
    crc_table[index] = value;
  }
  return true;
}();

}  // namespace

std::uint32_t crc32_ieee(const void* data, std::size_t size, std::uint32_t initial) {
  const auto* bytes = static_cast<const unsigned char*>(data);
  std::uint32_t crc = ~initial;
  for (std::size_t index = 0; index < size; ++index) {
    crc = crc_table[(crc ^ bytes[index]) & 0xFFU] ^ (crc >> 8);
  }
  return ~crc;
}

std::uint32_t crc32_ieee(std::span<const std::byte> data, std::uint32_t initial) {
  return crc32_ieee(data.data(), data.size(), initial);
}

}  // namespace lve
