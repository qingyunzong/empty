#include "drbdal/crc32c.hpp"

#include <array>

namespace drbdal {
namespace {

constexpr uint32_t kCrc32cPoly = 0x82F63B78u;

const std::array<uint32_t, 256>& crcTable() {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t crc = i;
            for (uint32_t bit = 0; bit < 8u; ++bit) {
                crc = (crc & 1u) != 0u ? (crc >> 1) ^ kCrc32cPoly : crc >> 1;
            }
            t[i] = crc;
        }
        return t;
    }();
    return table;
}

}  // namespace

uint32_t crc32cUpdate(uint32_t crc, const uint8_t* data, std::size_t length) {
    const auto& table = crcTable();
    for (std::size_t i = 0; i < length; ++i) {
        const uint32_t index = (crc ^ static_cast<uint32_t>(data[i])) & 0xFFu;
        crc = (crc >> 8) ^ table[index];
    }
    return crc;
}

uint32_t crc32c(const uint8_t* data, std::size_t length) {
    return crc32cUpdate(0xFFFFFFFFu, data, length) ^ 0xFFFFFFFFu;
}

}  // namespace drbdal
