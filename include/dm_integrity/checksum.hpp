#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace dm_integrity {

constexpr uint32_t kCrc32cPoly = 0x82F63B78u;  // Castagnoli, reflected

constexpr uint32_t crc32c_table_entry(uint32_t index) {
    uint32_t crc = index;
    for (int bit = 0; bit < 8; ++bit) {
        crc = (crc & 1u) != 0 ? (kCrc32cPoly ^ (crc >> 1)) : (crc >> 1);
    }
    return crc;
}

constexpr std::array<uint32_t, 256> make_crc32c_table() {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < 256; ++i) {
        table[i] = crc32c_table_entry(i);
    }
    return table;
}

inline constexpr std::array<uint32_t, 256> kCrc32cTable = make_crc32c_table();

// Standard CRC32C (Castagnoli): init/final xor value 0xffffffff.
inline uint32_t crc32c(const uint8_t* data, size_t length) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < length; ++i) {
        uint32_t index = (crc ^ static_cast<uint32_t>(data[i])) & 0xffu;
        crc = kCrc32cTable[static_cast<size_t>(index)] ^ (crc >> 8);
    }
    return crc ^ 0xffffffffu;
}

// Incremental variant with explicit initial value (no final xor), useful for
// building checksums over scattered buffers.
inline uint32_t crc32c_update(uint32_t crc, const uint8_t* data, size_t length) {
    for (size_t i = 0; i < length; ++i) {
        uint32_t index = (crc ^ static_cast<uint32_t>(data[i])) & 0xffu;
        crc = kCrc32cTable[static_cast<size_t>(index)] ^ (crc >> 8);
    }
    return crc;
}

inline uint32_t crc32c_finalize(uint32_t raw_crc) {
    return raw_crc ^ 0xffffffffu;
}

}  // namespace dm_integrity
