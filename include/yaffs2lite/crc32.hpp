#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace yaffs2lite {

// Self-contained CRC-32 (IEEE 802.3 / zlib polynomial, reflected),
// generated lazily so no third-party tables or libraries are needed.
inline uint32_t crc32(const uint8_t* data, std::size_t length,
                      uint32_t initial = 0xFFFFFFFFu) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1u) ? (0xEDB88320u ^ (value >> 1))
                                     : (value >> 1);
            }
            t[i] = value;
        }
        return t;
    }();

    uint32_t crc = initial;
    for (std::size_t i = 0; i < length; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

} // namespace yaffs2lite
