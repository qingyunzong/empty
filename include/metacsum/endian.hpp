#ifndef METACSUM_ENDIAN_HPP
#define METACSUM_ENDIAN_HPP

#include <cstdint>
#include <cstddef>

namespace metacsum {

inline void store_le16(std::uint8_t* dst, std::uint16_t value) noexcept {
    dst[0] = static_cast<std::uint8_t>(value & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
}

inline void store_le32(std::uint8_t* dst, std::uint32_t value) noexcept {
    dst[0] = static_cast<std::uint8_t>(value & 0xFFu);
    dst[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    dst[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
    dst[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
}

inline std::uint16_t load_le16(const std::uint8_t* src) noexcept {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(src[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(src[1]) << 8));
}

inline std::uint32_t load_le32(const std::uint8_t* src) noexcept {
    return static_cast<std::uint32_t>(src[0]) |
           (static_cast<std::uint32_t>(src[1]) << 8) |
           (static_cast<std::uint32_t>(src[2]) << 16) |
           (static_cast<std::uint32_t>(src[3]) << 24);
}

}  // namespace metacsum

#endif
