#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace ringlog::crc32c {

constexpr uint32_t polynomial = 0x82F63B78u;

constexpr uint32_t table_entry(uint32_t index) {
    uint32_t value = index;
    for (int bit = 0; bit < 8; ++bit) {
        value = (value >> 1) ^ (polynomial & static_cast<uint32_t>(-(value & 1u)));
    }
    return value;
}

constexpr std::array<uint32_t, 256> make_table() {
    std::array<uint32_t, 256> table{};
    for (uint32_t index = 0; index < table.size(); ++index) {
        table[index] = table_entry(index);
    }
    return table;
}

inline constexpr std::array<uint32_t, 256> table = make_table();

inline uint32_t checksum(const void* data, std::size_t length) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t index = 0; index < length; ++index) {
        crc = table[(crc ^ bytes[index]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

} // namespace ringlog::crc32c
