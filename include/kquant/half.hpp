#pragma once

#include <cstdint>
#include <cstring>

// Pure-integer IEEE 754 binary16 <-> binary32 conversion.
// No floating-point arithmetic is used by the bit-level routines: every shift,
// mask and rounding decision operates on uint32/uint16 bit patterns, so the
// behaviour is identical on every conforming C++17 target. Subnormals,
// round-to-nearest-even, overflow to +/-Inf and NaNs are all handled.
namespace kquant {

// FP32: 1 sign | 8 exponent (bias 127) | 23 mantissa
// FP16: 1 sign | 5 exponent (bias  15) | 10 mantissa
inline constexpr uint32_t F32_SIGN_BIT = 0x80000000u;
inline constexpr uint32_t F32_EXP_MASK = 0x7F800000u;
inline constexpr uint32_t F32_MAN_MASK = 0x007FFFFFu;

inline constexpr uint16_t F16_SIGN_BIT = 0x8000u;
inline constexpr uint16_t F16_EXP_MASK = 0x7C00u;
inline constexpr uint16_t F16_MAN_MASK = 0x03FFu;
inline constexpr uint16_t F16_INF_BITS = F16_EXP_MASK;

namespace detail {

// Round-to-nearest-even, dropping the lowest `drop` bits of an integer.
// An exact half (round bit set, all sticky bits clear) resolves toward the
// result whose retained LSB is zero.
inline uint32_t round_nearest_even(uint32_t value, uint32_t drop) {
    if (drop == 0u) {
        return value;
    }
    const uint32_t half = 1u << (drop - 1);
    const uint32_t mask = (1u << drop) - 1u;
    const uint32_t fraction = value & mask;
    const uint32_t kept = value >> drop;
    if (fraction < half) {
        return kept;
    }
    if (fraction > half) {
        return kept + 1u;
    }
    return (kept & 1u) ? (kept + 1u) : kept;
}

}  // namespace detail

// Convert raw IEEE binary32 bits to raw IEEE binary16 bits.
inline uint16_t fp32_bits_to_fp16_bits(uint32_t f) {
    const uint16_t sign = static_cast<uint16_t>((f >> 16) & F16_SIGN_BIT);
    const uint32_t exp_field = (f >> 23) & 0xFFu;
    const uint32_t man = f & F32_MAN_MASK;

    // +/-Inf and NaN.
    if (exp_field == 0xFFu) {
        if (man == 0u) {
            return static_cast<uint16_t>(sign | F16_INF_BITS);
        }
        uint16_t qman = static_cast<uint16_t>(man >> 13);
        if (qman == 0u) {
            qman = 1u;  // keep the result a quiet NaN
        }
        return static_cast<uint16_t>(sign | F16_INF_BITS | qman);
    }

    // Signed zero and FP32 subnormals (all below the FP16 subnormal range).
    if (exp_field == 0u) {
        return sign;
    }

    const int32_t unbiased = static_cast<int32_t>(exp_field) - 127;

    // Overflow beyond the largest finite binary16, 65504.0.
    if (unbiased > 15 || (unbiased == 15 && man > 0x007FE000u)) {
        return static_cast<uint16_t>(sign | F16_INF_BITS);
    }

    const uint32_t significand = (1u << 23) | man;  // restore implicit leading 1

    // Remains a binary16 normal when the unbiased exponent is in [-14, 15].
    if (unbiased >= -14) {
        const uint32_t rounded = detail::round_nearest_even(significand, 13);
        if (rounded == (1u << 11)) {
            // Rounding carried through the mantissa; advance the exponent.
            if (unbiased == 15) {
                return static_cast<uint16_t>(sign | F16_INF_BITS);
            }
            const uint16_t e16 = static_cast<uint16_t>((unbiased + 1 + 15) << 10);
            return static_cast<uint16_t>(sign | e16);
        }
        const uint16_t e16 = static_cast<uint16_t>((unbiased + 15) << 10);
        return static_cast<uint16_t>(sign | e16 |
                                     static_cast<uint16_t>(rounded & F16_MAN_MASK));
    }

    // Becomes a binary16 subnormal for unbiased exponents [-24, -15]. Since
    // the FP16 subnormal value is mant16 * 2^-24 while the FP32 value is
    // sig * 2^(u-23), mant16 = round(sig * 2^(u+1)); the integer drop count
    // applied to the 24-bit significand is therefore -(u+1).
    const int32_t drop = -(unbiased + 1);
    if (drop > 24) {
        return sign;  // below half of the smallest FP16 subnormal -> +/-0
    }
    const uint32_t rounded =
        detail::round_nearest_even(significand, static_cast<uint32_t>(drop));
    return static_cast<uint16_t>(sign | static_cast<uint16_t>(rounded & F16_MAN_MASK));
}

// Convert raw IEEE binary16 bits to raw IEEE binary32 bits.
inline uint32_t fp16_bits_to_fp32_bits(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & F16_SIGN_BIT) << 16;
    const uint32_t exp = h & F16_EXP_MASK;
    const uint32_t man = h & F16_MAN_MASK;

    // +/-Inf or NaN.
    if (exp == F16_INF_BITS) {
        return sign | F32_EXP_MASK | (man << 13);
    }

    // Subnormal or zero. A binary16 subnormal equals mant * 2^-24.
    if (exp == 0u) {
        if (man == 0u) {
            return sign;  // +/-0
        }
        // Normalize with integer shifts only: move the leading 1 up to bit 10.
        // After `positions` shifts the unbiased exponent is -24 + (10 - p).
        uint32_t m = man;
        int positions = 0;
        while ((m & 0x0400u) == 0u) {
            m <<= 1;
            ++positions;
        }
        const int32_t unbiased = -24 + (10 - positions);
        const uint32_t e32 = static_cast<uint32_t>(unbiased + 127) << 23;
        return sign | e32 | ((m & F16_MAN_MASK) << 13);
    }

    // Normal.
    const uint32_t e32 = ((exp >> 10) - 15u + 127u) << 23;
    return sign | e32 | (man << 13);
}

// Convenience wrappers using memcpy, the standards-safe bit reinterpretation.
inline float fp16_to_fp32(uint16_t h) {
    const uint32_t bits = fp16_bits_to_fp32_bits(h);
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

inline uint16_t fp32_to_fp16(float f) {
    uint32_t bits;
    std::memcpy(&bits, &f, sizeof(bits));
    return fp32_bits_to_fp16_bits(bits);
}

}  // namespace kquant
