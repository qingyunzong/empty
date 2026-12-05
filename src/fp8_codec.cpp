#include "fp8/fp8_codec.hpp"

#include <cmath>
#include <cstring>

namespace fp8 {
namespace {

std::uint32_t float_to_bits(float value) noexcept {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

float bits_to_float(std::uint32_t bits) noexcept {
  float value = 0.0F;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

// Round numerator / 2^shift to the nearest integer, with ties rounded to even.
std::uint64_t round_div_power_of_two_rne(std::uint32_t numerator,
                                          int shift) noexcept {
  if (shift <= 0) {
    return static_cast<std::uint64_t>(numerator) << (-shift);
  }
  if (shift >= 64) {
    return 0;
  }

  const std::uint64_t denominator = std::uint64_t{1} << shift;
  const std::uint64_t half = std::uint64_t{1} << (shift - 1);
  const std::uint64_t value = numerator;
  const std::uint64_t quotient = value / denominator;
  const std::uint64_t remainder = value % denominator;

  if (remainder < half) {
    return quotient;
  }
  if (remainder > half) {
    return quotient + 1;
  }
  return (quotient & std::uint64_t{1}) == 0 ? quotient : quotient + 1;
}

float decode_finite_code(std::uint8_t code, Fp8Format format) noexcept {
  const int mantissa_bits = fp8_mantissa_bits(format);
  const int exponent_bits = fp8_exponent_bits(format);
  const int bias = fp8_exponent_bias(format);

  const std::uint32_t sign_bits =
      (static_cast<std::uint32_t>(code) & 0x80U) << 24;
  const std::uint32_t mantissa_mask =
      (std::uint32_t{1} << mantissa_bits) - 1U;
  const std::uint32_t exponent_mask =
      (std::uint32_t{1} << exponent_bits) - 1U;
  const std::uint32_t mantissa =
      static_cast<std::uint32_t>(code) & mantissa_mask;
  const std::uint32_t exponent_field =
      (static_cast<std::uint32_t>(code) >> mantissa_bits) & exponent_mask;

  float value = 0.0F;
  if (exponent_field == 0U) {
    if (mantissa != 0U) {
      const int subnormal_exponent = 1 - bias - mantissa_bits;
      value = std::ldexp(static_cast<float>(mantissa),
                         subnormal_exponent);
    }
  } else {
    const float significand =
        1.0F + std::ldexp(static_cast<float>(mantissa), -mantissa_bits);
    value = std::ldexp(significand,
                       static_cast<int>(exponent_field) - bias);
  }

  return bits_to_float(float_to_bits(value) | sign_bits);
}

EncodeResult encode_checked_impl(Fp8Format format, float value) noexcept {
  const std::uint32_t bits = float_to_bits(value);
  const std::uint32_t sign_bits = bits & 0x80000000U;
  const std::uint8_t sign_code =
      static_cast<std::uint8_t>(sign_bits >> 24);
  const std::uint32_t absolute_bits = bits & 0x7FFFFFFFU;

  const int mantissa_bits = fp8_mantissa_bits(format);
  const int bias = fp8_exponent_bias(format);
  const std::uint32_t mantissa_mask =
      (std::uint32_t{1} << mantissa_bits) - 1U;
  const std::uint64_t mantissa_base = std::uint64_t{1} << mantissa_bits;

  if ((bits & 0x7F800000U) == 0x7F800000U) {
    if ((absolute_bits & 0x007FFFFFU) != 0U) {
      if (format == Fp8Format::E4M3) {
        return {static_cast<std::uint8_t>(0x7FU | sign_code),
                CodecStatus::NaN};
      }

      const std::uint32_t fraction = absolute_bits & 0x007FFFFFU;
      const std::uint32_t tagged_mantissa = fraction & 0x03U;
      if (fraction >= 0x00400001U && fraction <= 0x00400003U &&
          tagged_mantissa == fraction - 0x00400000U) {
        const std::uint32_t code =
            (std::uint32_t{31} << mantissa_bits) | tagged_mantissa |
            static_cast<std::uint32_t>(sign_code);
        return {static_cast<std::uint8_t>(code), CodecStatus::NaN};
      }

      const std::uint32_t canonical_code =
          (std::uint32_t{31} << mantissa_bits) | 2U |
          static_cast<std::uint32_t>(sign_code);
      return {static_cast<std::uint8_t>(canonical_code), CodecStatus::NaN};
    }

    if (format == Fp8Format::E4M3) {
      return {static_cast<std::uint8_t>(0x7EU | sign_code),
              CodecStatus::OverflowSaturated};
    }
    return {static_cast<std::uint8_t>(0x7CU | sign_code),
            CodecStatus::OverflowInfinity};
  }

  if (absolute_bits == 0U) {
    return {sign_code, CodecStatus::Ok};
  }

  const std::uint32_t exponent8 = absolute_bits >> 23;
  const std::uint32_t fraction23 = absolute_bits & 0x007FFFFFU;

  int normalized_exponent = 0;
  std::uint32_t significand = 0;

  if (exponent8 != 0U) {
    normalized_exponent = static_cast<int>(exponent8) - 127;
    significand = 0x00800000U | fraction23;
  } else {
    int highest_bit = 0;
    std::uint32_t probe = fraction23;
    while (probe > 1U) {
      probe >>= 1;
      ++highest_bit;
    }
    normalized_exponent = highest_bit - 149;
    significand = fraction23 << (23 - highest_bit);
  }

  const int minimum_normal_exponent = 1 - bias;
  std::uint32_t packed_code = 0;

  if (normalized_exponent < minimum_normal_exponent) {
    const int subnormal_quantum_exponent = 1 - bias - mantissa_bits;
    const int division_shift =
        23 + subnormal_quantum_exponent - normalized_exponent;
    const std::uint64_t rounded_mantissa =
        round_div_power_of_two_rne(significand, division_shift);

    if (rounded_mantissa >= mantissa_base) {
      packed_code = std::uint32_t{1} << mantissa_bits;
    } else {
      packed_code = static_cast<std::uint32_t>(rounded_mantissa);
    }
  } else {
    const int division_shift = 23 - mantissa_bits;
    const std::uint64_t rounded_significand =
        round_div_power_of_two_rne(significand, division_shift);

    std::uint32_t exponent_field =
        static_cast<std::uint32_t>(normalized_exponent + bias);
    std::uint32_t mantissa = 0;

    if (rounded_significand == 2U * mantissa_base) {
      mantissa = 0;
      exponent_field += 1U;
    } else {
      mantissa = static_cast<std::uint32_t>(
          rounded_significand - mantissa_base);
    }

    packed_code = (exponent_field << mantissa_bits) | mantissa;

    if (format == Fp8Format::E4M3) {
      if (exponent_field > 15U ||
          (exponent_field == 15U && mantissa == mantissa_mask)) {
        return {static_cast<std::uint8_t>(0x7EU | sign_code),
                CodecStatus::OverflowSaturated};
      }
    } else if (exponent_field >= 31U) {
      return {static_cast<std::uint8_t>(0x7CU | sign_code),
              CodecStatus::OverflowInfinity};
    }
  }

  return {static_cast<std::uint8_t>(packed_code |
                                    static_cast<std::uint32_t>(sign_code)),
          CodecStatus::Ok};
}

}  // namespace

std::uint8_t encode_e4m3(float value) noexcept {
  return encode_e4m3_checked(value).code;
}

std::uint8_t encode_e5m2(float value) noexcept {
  return encode_e5m2_checked(value).code;
}

EncodeResult encode_e4m3_checked(float value) noexcept {
  return encode_checked_impl(Fp8Format::E4M3, value);
}

EncodeResult encode_e5m2_checked(float value) noexcept {
  return encode_checked_impl(Fp8Format::E5M2, value);
}

float decode_e4m3(std::uint8_t code) noexcept {
  if (is_e4m3_nan_code(code)) {
    const std::uint32_t sign_bits =
        (static_cast<std::uint32_t>(code) & 0x80U) << 24;
    return bits_to_float(sign_bits | 0x7FC00000U);
  }
  return decode_finite_code(code, Fp8Format::E4M3);
}

float decode_e5m2(std::uint8_t code) noexcept {
  if ((static_cast<std::uint32_t>(code) & 0x7CU) == 0x7CU) {
    const std::uint32_t sign_bits =
        (static_cast<std::uint32_t>(code) & 0x80U) << 24;
    if ((code & 0x03U) == 0U) {
      return bits_to_float(sign_bits | 0x7F800000U);
    }
    const std::uint32_t tagged_payload =
        0x00400000U | static_cast<std::uint32_t>(code & 0x03U);
    return bits_to_float(sign_bits | 0x7F800000U | tagged_payload);
  }
  return decode_finite_code(code, Fp8Format::E5M2);
}

std::uint8_t encode_fp8(Fp8Format format, float value) noexcept {
  return encode_fp8_checked(format, value).code;
}

float decode_fp8(Fp8Format format, std::uint8_t code) noexcept {
  return format == Fp8Format::E4M3 ? decode_e4m3(code)
                                   : decode_e5m2(code);
}

EncodeResult encode_fp8_checked(Fp8Format format, float value) noexcept {
  return format == Fp8Format::E4M3 ? encode_e4m3_checked(value)
                                   : encode_e5m2_checked(value);
}

}  // namespace fp8
