#pragma once

#include <cstddef>
#include <cstdint>

namespace ringlog::encoding {

constexpr std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

constexpr void put_u16(std::uint8_t* target, std::uint16_t value) {
    target[0] = static_cast<std::uint8_t>(value & 0xFFu);
    target[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
}

constexpr void put_u32(std::uint8_t* target, std::uint32_t value) {
    target[0] = static_cast<std::uint8_t>(value & 0xFFu);
    target[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    target[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
    target[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
}

constexpr void put_u64(std::uint8_t* target, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        target[shift / 8] = static_cast<std::uint8_t>((value >> shift) & 0xFFu);
    }
}

constexpr std::uint16_t get_u16(const std::uint8_t* source) {
    return static_cast<std::uint16_t>(source[0] | (static_cast<std::uint16_t>(source[1]) << 8));
}

constexpr std::uint32_t get_u32(const std::uint8_t* source) {
    return static_cast<std::uint32_t>(source[0]) |
           (static_cast<std::uint32_t>(source[1]) << 8) |
           (static_cast<std::uint32_t>(source[2]) << 16) |
           (static_cast<std::uint32_t>(source[3]) << 24);
}

constexpr std::uint64_t get_u64(const std::uint8_t* source) {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 8) {
        value |= static_cast<std::uint64_t>(source[shift / 8]) << shift;
    }
    return value;
}

} // namespace ringlog::encoding
