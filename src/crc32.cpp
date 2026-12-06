#include "bcfs/crc32.h"

#include <array>

namespace bcfs {

namespace {

struct CrcTable {
    std::array<uint32_t, 256> values{};

    constexpr CrcTable() noexcept {
        constexpr uint32_t kPoly = 0xedb88320u;
        for (uint32_t i = 0; i < values.size(); ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) != 0 ? kPoly ^ (c >> 1) : c >> 1;
            }
            values[i] = c;
        }
    }
};

constexpr CrcTable kTable{};

}  // namespace

uint32_t crc32_ieee(const void* data, std::size_t len, uint32_t crc) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    crc = crc ^ 0xffffffffu;
    for (std::size_t i = 0; i < len; ++i) {
        crc = kTable.values[(crc ^ p[i]) & 0xffu] ^ (crc >> 8);
    }
    return crc ^ 0xffffffffu;
}

}  // namespace bcfs
