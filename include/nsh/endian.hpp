#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace nsh::detail {

// Explicit network byte order (big endian) accessors. The NSH wire format is
// defined in network byte order by RFC 8300; encoding it by hand keeps the
// library independent of native endianness and of compiler bit-field layout.

inline void put_u8(uint8_t* dst, uint8_t value) noexcept { dst[0] = value; }

inline uint8_t get_u8(const uint8_t* src) noexcept { return src[0]; }

inline void put_u16(uint8_t* dst, uint16_t value) noexcept {
    dst[0] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    dst[1] = static_cast<uint8_t>(value & 0xFFu);
}

inline uint16_t get_u16(const uint8_t* src) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                                 static_cast<uint16_t>(src[1]));
}

inline void put_u24(uint8_t* dst, uint32_t value) noexcept {
    dst[0] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    dst[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>(value & 0xFFu);
}

inline uint32_t get_u24(const uint8_t* src) noexcept {
    return (static_cast<uint32_t>(src[0]) << 16) |
           (static_cast<uint32_t>(src[1]) << 8) | static_cast<uint32_t>(src[2]);
}

inline void put_u32(uint8_t* dst, uint32_t value) noexcept {
    dst[0] = static_cast<uint8_t>((value >> 24) & 0xFFu);
    dst[1] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    dst[2] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    dst[3] = static_cast<uint8_t>(value & 0xFFu);
}

inline uint32_t get_u32(const uint8_t* src) noexcept {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) |
           static_cast<uint32_t>(src[3]);
}

}  // namespace nsh::detail
