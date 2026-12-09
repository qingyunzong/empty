#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace mdv {

inline constexpr std::uint32_t kCrc32Polynomial = 0xEDB88320u;

namespace detail {

constexpr std::array<std::uint32_t, 256> build_crc32_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) ? (kCrc32Polynomial ^ (crc >> 1))
                             : (crc >> 1);
        }
        table[i] = crc;
    }
    return table;
}

} // namespace detail

// Reflected CRC-32 (IEEE 802.3 / zlib polynomial 0xEDB88320). Two entry
// points are provided:
//   * Crc32::compute -> initial value 0, no final XOR. This is exactly the
//     kernel's crc32_le(0, ...) used for the MD v1.x sb_csum.
//   * Crc32::zlib    -> initial value 0xFFFFFFFF, final XOR 0xFFFFFFFF,
//     matching the classic 0xCBF43926 check value.
// All arithmetic is performed in std::uint32_t so the accumulator wraps at
// 2^32 by definition (unsigned overflow is well defined); a corrupted
// superblock cannot disturb the checksum accumulator.
class Crc32 {
public:
    static constexpr std::uint32_t kPolynomial = kCrc32Polynomial;

    static constexpr std::array<std::uint32_t, 256> kTable =
        detail::build_crc32_table();

    static constexpr std::uint32_t kZlibInitial = 0xffffffffu;

    constexpr explicit Crc32(std::uint32_t initial = 0) noexcept
        : crc_(initial) {}

    constexpr std::uint32_t state() const noexcept { return crc_; }

    constexpr void update(const std::uint8_t byte) noexcept {
        const std::uint32_t index =
            (crc_ ^ static_cast<std::uint32_t>(byte)) & 0xffu;
        crc_ = kTable[static_cast<std::size_t>(index)] ^ (crc_ >> 8);
    }

    constexpr void update(std::span<const std::uint8_t> bytes) noexcept {
        for (const std::uint8_t byte : bytes) {
            update(byte);
        }
    }

    // One-shot helper.
    static std::uint32_t compute(std::span<const std::uint8_t> bytes) noexcept {
        Crc32 crc;
        crc.update(bytes);
        return crc.state();
    }

    // Standard zlib/IEEE CRC32: reflected update starting from 0xFFFFFFFF
    // with the final value inverted; matches the 0xCBF43926 check value.
    static std::uint32_t zlib(std::span<const std::uint8_t> bytes) noexcept {
        Crc32 crc(kZlibInitial);
        crc.update(bytes);
        return crc.state() ^ 0xffffffffu;
    }

private:
    std::uint32_t crc_{0};
};

} // namespace mdv
