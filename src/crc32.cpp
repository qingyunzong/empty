#include "crc32.hpp"

#include <array>

namespace mini_blobdb {
namespace {

constexpr std::uint32_t kPolynomial = 0xEDB88320U;

std::array<std::uint32_t, 256> BuildTable() {
  std::array<std::uint32_t, 256> table{};
  for (std::uint32_t i = 0; i < table.size(); ++i) {
    std::uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit) {
      const std::uint32_t mask = -(crc & 1U);
      crc = (crc >> 1) ^ (kPolynomial & mask);
    }
    table[i] = crc;
  }
  return table;
}

const std::array<std::uint32_t, 256> kCrcTable = BuildTable();

}  // namespace

std::uint32_t Crc32(const void* data, std::size_t length,
                    std::uint32_t previous) {
  const auto* bytes = static_cast<const unsigned char*>(data);
  std::uint32_t crc = previous ^ 0xFFFFFFFFU;
  for (std::size_t i = 0; i < length; ++i) {
    const std::uint8_t index =
        static_cast<std::uint8_t>(crc ^ bytes[i]);
    crc = (crc >> 8) ^ kCrcTable[index];
  }
  return crc ^ 0xFFFFFFFFU;
}

std::uint32_t Crc32(const std::string& data, std::uint32_t previous) {
  return Crc32(data.data(), data.size(), previous);
}

}  // namespace mini_blobdb
