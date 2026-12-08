#include "format.h"

#include <array>
#include <cstring>

namespace f2fsro::detail {

uint16_t le16_at(const std::byte* p) noexcept {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t le32_at(const std::byte* p) noexcept {
    return static_cast<uint32_t>(le16_at(p)) |
           (static_cast<uint32_t>(le16_at(p + 2)) << 16);
}

uint64_t le64_at(const std::byte* p) noexcept {
    return static_cast<uint64_t>(le32_at(p)) |
           (static_cast<uint64_t>(le32_at(p + 4)) << 32);
}

uint32_t crc32_le(std::span<const std::byte> bytes, uint32_t seed) noexcept {
    static constexpr std::array<uint32_t, 16> table = {
        0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
        0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
        0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
        0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu};

    uint32_t crc = seed ^ 0xffffffffu;
    for (std::byte raw : bytes) {
        const uint8_t value = static_cast<uint8_t>(raw);
        crc ^= value;
        crc = (crc >> 4) ^ table[crc & 0x0fu];
        crc = (crc >> 4) ^ table[crc & 0x0fu];
    }
    return crc ^ 0xffffffffu;
}

uint16_t popcount128(const uint8_t bitmap[120], uint32_t valid_bits) noexcept {
    uint32_t count = 0;
    const uint32_t full_bytes = valid_bits / 8u;
    for (uint32_t i = 0; i < full_bytes && i < 120u; ++i) {
        count += static_cast<uint32_t>(__builtin_popcount(bitmap[i]));
    }
    if (full_bytes < 120u && valid_bits % 8u != 0u) {
        const uint8_t mask = static_cast<uint8_t>((1u << (valid_bits % 8u)) - 1u);
        count += static_cast<uint32_t>(__builtin_popcount(bitmap[full_bytes] & mask));
    }
    return static_cast<uint16_t>(count);
}

}  // namespace f2fsro::detail
