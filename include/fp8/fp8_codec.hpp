#pragma once

#include <cstddef>
#include <cstdint>

namespace fp8 {

enum class Fp8Format : std::uint8_t {
  E4M3 = 0,
  E5M2 = 1,
};

enum class CodecStatus : std::uint8_t {
  Ok,
  NaN,
  Infinity,
  OverflowSaturated,
  OverflowInfinity,
};

struct EncodeResult {
  std::uint8_t code = 0;
  CodecStatus status = CodecStatus::Ok;
};

std::uint8_t encode_e4m3(float value) noexcept;
float decode_e4m3(std::uint8_t code) noexcept;

std::uint8_t encode_e5m2(float value) noexcept;
float decode_e5m2(std::uint8_t code) noexcept;

EncodeResult encode_e4m3_checked(float value) noexcept;
EncodeResult encode_e5m2_checked(float value) noexcept;

std::uint8_t encode_fp8(Fp8Format format, float value) noexcept;
float decode_fp8(Fp8Format format, std::uint8_t code) noexcept;
EncodeResult encode_fp8_checked(Fp8Format format, float value) noexcept;

constexpr float fp8_max_finite(Fp8Format format) noexcept {
  return format == Fp8Format::E4M3 ? 448.0F : 57344.0F;
}

constexpr int fp8_mantissa_bits(Fp8Format format) noexcept {
  return format == Fp8Format::E4M3 ? 3 : 2;
}

constexpr int fp8_exponent_bits(Fp8Format format) noexcept {
  return format == Fp8Format::E4M3 ? 4 : 5;
}

constexpr int fp8_exponent_bias(Fp8Format format) noexcept {
  return format == Fp8Format::E4M3 ? 7 : 15;
}

constexpr std::uint8_t e4m3_max_finite_code() noexcept {
  return 0x7EU;
}

constexpr std::uint8_t e5m2_max_finite_code() noexcept {
  return 0x7BU;
}

constexpr bool is_e4m3_nan_code(std::uint8_t code) noexcept {
  return code == 0x7FU || code == 0xFFU;
}

constexpr bool is_e5m2_infinity_code(std::uint8_t code) noexcept {
  return (code & 0x7FU) == 0x7CU;
}

constexpr bool is_e5m2_nan_code(std::uint8_t code) noexcept {
  return (code & 0x7CU) == 0x7CU && (code & 0x03U) != 0U;
}

constexpr bool is_fp8_subnormal_code(Fp8Format format,
                                     std::uint8_t code) noexcept {
  const int mantissa_bits = fp8_mantissa_bits(format);
  const std::uint32_t positive = static_cast<std::uint32_t>(code) & 0x7FU;
  const std::uint32_t exponent_field = positive >> mantissa_bits;
  const std::uint32_t mantissa_mask =
      (std::uint32_t{1} << mantissa_bits) - 1U;
  const std::uint32_t mantissa = positive & mantissa_mask;
  return exponent_field == 0U && mantissa != 0U;
}

}  // namespace fp8
