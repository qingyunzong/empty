#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace scsiparse::detail {

// Every load is assembled byte-by-byte. There is never an unaligned multi-byte
// access and never a type-punning reinterpretation, so the routines are free
// of undefined behavior on any architecture and alignment.

[[nodiscard]] constexpr std::uint8_t load_u8(const std::byte* p) noexcept {
    return static_cast<std::uint8_t>(*p);
}

[[nodiscard]] constexpr std::uint16_t load_be16(const std::byte* p) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(load_u8(p)) << 8) |
         static_cast<std::uint16_t>(load_u8(p + 1)));
}

[[nodiscard]] constexpr std::uint32_t load_be24(const std::byte* p) noexcept {
    return (static_cast<std::uint32_t>(load_u8(p)) << 16) |
           (static_cast<std::uint32_t>(load_u8(p + 1)) << 8) |
           static_cast<std::uint32_t>(load_u8(p + 2));
}

[[nodiscard]] constexpr std::uint32_t load_be32(const std::byte* p) noexcept {
    return (static_cast<std::uint32_t>(load_u8(p)) << 24) |
           (static_cast<std::uint32_t>(load_u8(p + 1)) << 16) |
           (static_cast<std::uint32_t>(load_u8(p + 2)) << 8) |
           static_cast<std::uint32_t>(load_u8(p + 3));
}

[[nodiscard]] constexpr std::uint64_t load_be64(const std::byte* p) noexcept {
    return (static_cast<std::uint64_t>(load_u8(p)) << 56) |
           (static_cast<std::uint64_t>(load_u8(p + 1)) << 48) |
           (static_cast<std::uint64_t>(load_u8(p + 2)) << 40) |
           (static_cast<std::uint64_t>(load_u8(p + 3)) << 32) |
           (static_cast<std::uint64_t>(load_u8(p + 4)) << 24) |
           (static_cast<std::uint64_t>(load_u8(p + 5)) << 16) |
           (static_cast<std::uint64_t>(load_u8(p + 6)) << 8) |
           static_cast<std::uint64_t>(load_u8(p + 7));
}

[[nodiscard]] inline std::span<const std::byte> as_bytes(const void* data,
                                                         std::size_t size) noexcept {
    return {static_cast<const std::byte*>(data), size};
}

[[nodiscard]] inline std::span<const std::byte> as_bytes(
    std::span<const std::uint8_t> frame) noexcept {
    return {reinterpret_cast<const std::byte*>(frame.data()), frame.size()};
}

} // namespace scsiparse::detail
