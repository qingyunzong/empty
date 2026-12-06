#include "metacsum/crc32c.hpp"

#include <array>

namespace metacsum {

namespace {

struct Crc32cTable {
    std::array<std::uint32_t, 256> entries{};

    constexpr Crc32cTable() {
        for (std::uint32_t index = 0; index < 256u; ++index) {
            std::uint32_t crc = index;
            for (int bit = 0; bit < 8; ++bit) {
                const std::uint32_t mask = 0u - (crc & 1u);
                crc = (crc >> 1) ^ (CRC32C_POLY & mask);
            }
            entries[static_cast<std::size_t>(index)] = crc;
        }
    }
};

constexpr Crc32cTable kCrc32cTable{};

}  // namespace

std::uint32_t crc32c_feed(std::uint32_t crc,
                          const std::uint8_t* data,
                          std::size_t len) noexcept {
    for (std::size_t i = 0; i < len; ++i) {
        const std::uint8_t index =
            static_cast<std::uint8_t>((crc ^ data[i]) & 0xFFu);
        crc = kCrc32cTable.entries[static_cast<std::size_t>(index)] ^
              (crc >> 8);
    }
    return crc;
}

std::uint32_t crc32c(const std::uint8_t* data, std::size_t len) noexcept {
    return crc32c_feed(CRC32C_INIT, data, len) ^ CRC32C_INIT;
}

std::uint32_t crc32c_feed_le32(std::uint32_t crc,
                               std::uint32_t value) noexcept {
    std::uint8_t bytes[4];
    bytes[0] = static_cast<std::uint8_t>(value & 0xFFu);
    bytes[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    bytes[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
    bytes[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
    return crc32c_feed(crc, bytes, sizeof(bytes));
}

std::uint32_t crc32c_seed_from_uuid(
        const std::uint8_t fs_uuid[16]) noexcept {
    return crc32c_feed(CRC32C_INIT, fs_uuid, 16);
}

}  // namespace metacsum
