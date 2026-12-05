#pragma once

#include <cstdint>

namespace dm_integrity {

inline void put_le16(uint8_t* p, uint16_t value) {
    p[0] = static_cast<uint8_t>(value & 0xffu);
    p[1] = static_cast<uint8_t>((value >> 8) & 0xffu);
}

inline void put_le32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value & 0xffu);
    p[1] = static_cast<uint8_t>((value >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((value >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((value >> 24) & 0xffu);
}

inline void put_le64(uint8_t* p, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((value >> static_cast<unsigned>(i * 8)) & 0xffu);
    }
}

inline uint16_t get_le16(const uint8_t* p) {
    return static_cast<uint16_t>(
        static_cast<uint16_t>(p[0]) |
        static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t get_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t get_le64(const uint8_t* p) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(p[i]) << static_cast<unsigned>(i * 8);
    }
    return value;
}

}  // namespace dm_integrity
