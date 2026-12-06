#pragma once

#include <array>
#include <cstdint>

namespace draid::gf256 {

inline constexpr std::uint8_t kPrimitivePolynomialLow = 0x1D;
inline constexpr std::uint16_t kPrimitivePolynomial = 0x11D;

inline constexpr std::uint8_t raw_multiply(std::uint8_t left, std::uint8_t right) noexcept {
    unsigned value = left;
    std::uint8_t result = 0;
    for (int bit = 0; bit < 8; ++bit) {
        if ((right & 1U) != 0U) {
            result ^= static_cast<std::uint8_t>(value & 0xFFU);
        }
        right = static_cast<std::uint8_t>(right >> 1);
        value <<= 1;
        if ((value & 0x100U) != 0U) {
            value ^= kPrimitivePolynomial;
        }
    }
    return result;
}

inline const std::array<std::uint8_t, 256>& exponent_table() {
    static const std::array<std::uint8_t, 256> table = []() {
        std::array<std::uint8_t, 256> generated{};
        unsigned value = 1;
        for (std::uint32_t exponent = 0; exponent < 255U; ++exponent) {
            generated[exponent] = static_cast<std::uint8_t>(value);
            value = raw_multiply(static_cast<std::uint8_t>(value), 2U);
        }
        return generated;
    }();
    return table;
}

inline const std::array<std::uint8_t, 256>& logarithm_table() {
    static const std::array<std::uint8_t, 256> table = []() {
        std::array<std::uint8_t, 256> generated{};
        const auto& exponents = exponent_table();
        for (std::uint32_t exponent = 0; exponent < 255U; ++exponent) {
            generated[exponents[exponent]] = static_cast<std::uint8_t>(exponent);
        }
        return generated;
    }();
    return table;
}

inline std::uint8_t multiply(std::uint8_t left, std::uint8_t right) noexcept {
    if (left == 0U || right == 0U) {
        return 0;
    }
    const auto& logarithms = logarithm_table();
    const auto& exponents = exponent_table();
    unsigned sum = static_cast<unsigned>(logarithms[left]) +
                   static_cast<unsigned>(logarithms[right]);
    if (sum >= 255U) {
        sum -= 255U;
    }
    return exponents[sum];
}

inline std::uint8_t alpha_power(std::uint32_t exponent) noexcept {
    return exponent_table()[exponent % 255U];
}

inline std::uint8_t inverse(std::uint8_t value) noexcept {
    if (value == 0U) {
        return 0;
    }
    const std::uint32_t logarithm = logarithm_table()[value];
    return exponent_table()[(255U - logarithm) % 255U];
}

} // namespace draid::gf256
