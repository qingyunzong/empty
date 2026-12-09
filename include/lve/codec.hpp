#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace lve::codec {

inline void put_u32(std::vector<std::byte>& output, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    output.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
  }
}

inline void put_u64(std::vector<std::byte>& output, std::uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    output.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
  }
}

inline void write_u32_at(std::span<std::byte> output, std::size_t offset, std::uint32_t value) {
  for (int index = 0; index < 4; ++index) {
    output[offset + static_cast<std::size_t>(index)] =
        static_cast<std::byte>((value >> (8 * index)) & 0xFFU);
  }
}

inline void write_u64_at(std::span<std::byte> output, std::size_t offset, std::uint64_t value) {
  for (int index = 0; index < 8; ++index) {
    output[offset + static_cast<std::size_t>(index)] =
        static_cast<std::byte>((value >> (8 * index)) & 0xFFU);
  }
}

inline std::uint32_t get_u32(std::span<const std::byte> input, std::size_t offset) {
  std::uint32_t value = 0;
  for (int index = 0; index < 4; ++index) {
    const auto byte = std::to_integer<std::uint8_t>(input[offset + static_cast<std::size_t>(index)]);
    value |= static_cast<std::uint32_t>(byte) << (8 * index);
  }
  return value;
}

inline std::uint64_t get_u64(std::span<const std::byte> input, std::size_t offset) {
  std::uint64_t value = 0;
  for (int index = 0; index < 8; ++index) {
    const auto byte = std::to_integer<std::uint8_t>(input[offset + static_cast<std::size_t>(index)]);
    value |= static_cast<std::uint64_t>(byte) << (8 * index);
  }
  return value;
}

inline void put_bytes(std::vector<std::byte>& output, const char* bytes, std::size_t size) {
  const auto* source = reinterpret_cast<const std::byte*>(bytes);
  output.insert(output.end(), source, source + size);
}

}  // namespace lve::codec
