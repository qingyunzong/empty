#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace nf4 {

inline constexpr std::size_t NF4_CODE_COUNT = 16;
inline constexpr std::size_t DEFAULT_BLOCK_SIZE = 64;
inline constexpr std::size_t DEFAULT_DOUBLE_BLOCK_SIZE = 256;
inline constexpr std::int32_t SECOND_LEVEL_SIGNED_MAX = 127;

enum class NibbleOrder : std::uint8_t {
  LowEvenHighOdd = 0,
  HighEvenLowOdd = 1,
};

inline constexpr std::array<float, NF4_CODE_COUNT> NF4_TABLE = {{
    -1.0f,
    -0.6961928009986877f,
    -0.5250730514526367f,
    -0.39491748809814453f,
    -0.28444138169288635f,
    -0.18477343022823334f,
    -0.10184620320796967f,
    0.0f,
    0.10184620320796967f,
    0.18477343022823334f,
    0.28444138169288635f,
    0.39491748809814453f,
    0.5250730514526367f,
    0.6961928009986877f,
    0.8482443690300f,
    1.0f,
}};

struct QuantizeOptions {
  std::size_t block_size = DEFAULT_BLOCK_SIZE;
  NibbleOrder nibble_order = NibbleOrder::LowEvenHighOdd;
};

struct FloatMatrixView {
  const float* data = nullptr;
  std::size_t rows = 0;
  std::size_t cols = 0;
  std::size_t row_stride = 0;

  [[nodiscard]] std::size_t stride() const noexcept {
    return row_stride == 0 ? cols : row_stride;
  }
};

struct CompressionStats {
  std::size_t parameters = 0;
  std::size_t primary_blocks = 0;
  std::size_t packed_bytes = 0;
  std::size_t code_payload_bits = 0;
  std::size_t packed_code_bits = 0;

  std::size_t single_scale_bits = 0;
  std::size_t single_total_bits = 0;
  double single_bits_per_parameter = 0.0;
  double single_fp32_compression_ratio = 0.0;
  double single_metadata_bits_per_parameter = 0.0;

  std::size_t double_scale_code_count = 0;
  std::size_t double_groups = 0;
  std::size_t double_scale_code_bits = 0;
  std::size_t double_offset_bits = 0;
  std::size_t double_step_bits = 0;
  std::size_t double_metadata_bits = 0;
  std::size_t double_total_bits = 0;
  double double_bits_per_parameter = 0.0;
  double double_fp32_compression_ratio = 0.0;
  double double_metadata_bits_per_parameter = 0.0;
  double paper_qlora_metadata_bits_per_parameter = 0.0;
};

struct DoubleQuantState {
  std::size_t double_block_size = DEFAULT_DOUBLE_BLOCK_SIZE;
  std::vector<std::int8_t> q_absmax;
  std::vector<float> mean_offsets;
  std::vector<float> scale_steps;
  std::vector<float> restored_scales;
};

struct NF4Tensor {
  std::size_t rows = 0;
  std::size_t cols = 0;
  std::size_t block_size = DEFAULT_BLOCK_SIZE;
  NibbleOrder nibble_order = NibbleOrder::LowEvenHighOdd;
  std::vector<std::uint8_t> packed;
  std::vector<float> scales;

  [[nodiscard]] std::size_t parameter_count() const noexcept {
    return rows * cols;
  }

  [[nodiscard]] std::size_t block_count() const noexcept {
    if (block_size == 0 || parameter_count() == 0) {
      return 0;
    }
    return (parameter_count() + block_size - 1) / block_size;
  }

  [[nodiscard]] std::uint8_t code_at(std::size_t index) const;
  [[nodiscard]] float dequantize_at(std::size_t index) const;
  [[nodiscard]] std::vector<float> dequantize() const;
};

struct DoubleQuantizedNF4 {
  NF4Tensor codes;
  DoubleQuantState state;
};

inline std::uint8_t pack_nibbles(std::uint8_t low_nibble,
                                std::uint8_t high_nibble) noexcept {
  return static_cast<std::uint8_t>((low_nibble & 0x0FU) |
                                    ((high_nibble & 0x0FU) << 4));
}

inline std::pair<std::uint8_t, std::uint8_t> unpack_nibbles(
    std::uint8_t byte) noexcept {
  return {static_cast<std::uint8_t>(byte & 0x0FU),
          static_cast<std::uint8_t>((byte >> 4) & 0x0FU)};
}

inline std::uint8_t pack_code_pair(std::uint8_t even_code,
                                   std::uint8_t odd_code,
                                   NibbleOrder order) noexcept {
  const std::uint8_t even = static_cast<std::uint8_t>(even_code & 0x0FU);
  const std::uint8_t odd = static_cast<std::uint8_t>(odd_code & 0x0FU);
  if (order == NibbleOrder::LowEvenHighOdd) {
    return pack_nibbles(even, odd);
  }
  return static_cast<std::uint8_t>((static_cast<unsigned>(even) << 4) |
                                   static_cast<unsigned>(odd));
}

inline std::pair<std::uint8_t, std::uint8_t> unpack_code_pair(
    std::uint8_t byte, NibbleOrder order) noexcept {
  if (order == NibbleOrder::LowEvenHighOdd) {
    const auto nibbles = unpack_nibbles(byte);
    return nibbles;
  }
  return {static_cast<std::uint8_t>((byte >> 4) & 0x0FU),
          static_cast<std::uint8_t>(byte & 0x0FU)};
}

inline std::vector<std::uint8_t> pack_nf4_codes(
    const std::uint8_t* codes, std::size_t count,
    NibbleOrder order = NibbleOrder::LowEvenHighOdd) {
  if (codes == nullptr && count != 0) {
    throw std::invalid_argument("nf4: null code pointer");
  }
  std::vector<std::uint8_t> packed((count + 1U) / 2U);
  for (std::size_t pair_index = 0; pair_index < count; pair_index += 2U) {
    const std::uint8_t even = codes[pair_index];
    const std::uint8_t odd = pair_index + 1U < count ? codes[pair_index + 1U]
                                                     : std::uint8_t{0};
    packed[pair_index / 2U] = pack_code_pair(even, odd, order);
  }
  return packed;
}

inline std::vector<std::uint8_t> unpack_nf4_codes(
    const std::vector<std::uint8_t>& packed, std::size_t count,
    NibbleOrder order = NibbleOrder::LowEvenHighOdd) {
  const std::size_t required_bytes = (count + 1U) / 2U;
  if (packed.size() != required_bytes) {
    throw std::invalid_argument("nf4: packed size does not match code count");
  }
  std::vector<std::uint8_t> codes(count);
  for (std::size_t index = 0; index < count; ++index) {
    const auto pair = unpack_code_pair(packed[index / 2U], order);
    codes[index] = (index & 1U) == 0U ? pair.first : pair.second;
  }
  return codes;
}

[[nodiscard]] std::uint8_t nearest_nf4_code(float normalized_value) noexcept;

[[nodiscard]] NF4Tensor quantize_nf4(
    const float* weights, std::size_t count,
    const QuantizeOptions& options = QuantizeOptions{});

[[nodiscard]] NF4Tensor quantize_nf4_matrix(
    const float* row_major_weights, std::size_t rows, std::size_t cols,
    const QuantizeOptions& options = QuantizeOptions{});

[[nodiscard]] DoubleQuantState quantize_absmax_scales(
    const float* absmax_scales, std::size_t scale_count,
    std::size_t double_block_size = DEFAULT_DOUBLE_BLOCK_SIZE);

[[nodiscard]] float restore_absmax_scale(const DoubleQuantState& state,
                                         std::size_t block_index);

[[nodiscard]] std::vector<float> restore_absmax_scales(
    const DoubleQuantState& state);

[[nodiscard]] DoubleQuantizedNF4 quantize_nf4_double(
    const float* weights, std::size_t count,
    const QuantizeOptions& options = QuantizeOptions{},
    std::size_t double_block_size = DEFAULT_DOUBLE_BLOCK_SIZE);

[[nodiscard]] DoubleQuantizedNF4 quantize_nf4_double_matrix(
    const float* row_major_weights, std::size_t rows, std::size_t cols,
    const QuantizeOptions& options = QuantizeOptions{},
    std::size_t double_block_size = DEFAULT_DOUBLE_BLOCK_SIZE);

[[nodiscard]] std::vector<float> dequantize_double_nf4(
    const DoubleQuantizedNF4& quantized);

[[nodiscard]] std::vector<float> matmul_nf4(const FloatMatrixView& x,
                                           const NF4Tensor& w_nf4);

[[nodiscard]] std::vector<float> matmul_nf4(const FloatMatrixView& x,
                                           const DoubleQuantizedNF4& w_nf4);

[[nodiscard]] std::vector<float> matmul_nf4(
    const std::vector<float>& x, std::size_t m, std::size_t k,
    const NF4Tensor& w_nf4);

[[nodiscard]] std::vector<float> matmul_nf4(
    const std::vector<float>& x, std::size_t m, std::size_t k,
    const DoubleQuantizedNF4& w_nf4);

[[nodiscard]] std::vector<float> matmul_nf4(const std::vector<float>& x,
                                           const NF4Tensor& w_nf4);

[[nodiscard]] std::vector<float> matmul_nf4(
    const std::vector<float>& x, const DoubleQuantizedNF4& w_nf4);

[[nodiscard]] std::vector<float> matmul_nf4(const float* x, std::size_t m,
                                           const NF4Tensor& w_nf4);

[[nodiscard]] std::vector<float> matmul_float(const FloatMatrixView& x,
                                              const float* w_row_major,
                                              std::size_t k,
                                              std::size_t n);

[[nodiscard]] CompressionStats build_compression_stats(
    const NF4Tensor& w_nf4, const DoubleQuantState* double_state = nullptr);

[[nodiscard]] std::string format_compression_stats(
    const CompressionStats& stats);

[[nodiscard]] double mean_squared_error(const float* expected,
                                        const float* actual,
                                        std::size_t count);

[[nodiscard]] double max_abs_error(const float* expected,
                                   const float* actual,
                                   std::size_t count);

[[nodiscard]] bool all_finite(const float* values, std::size_t count) noexcept;

}  // namespace nf4

using nf4::NF4_CODE_COUNT;
using nf4::NF4_TABLE;
using nf4::NibbleOrder;
using nf4::QuantizeOptions;
using nf4::FloatMatrixView;
using nf4::CompressionStats;
using nf4::DoubleQuantState;
using nf4::NF4Tensor;
using nf4::DoubleQuantizedNF4;
using nf4::nearest_nf4_code;
using nf4::pack_nibbles;
using nf4::unpack_nibbles;
using nf4::pack_code_pair;
using nf4::unpack_code_pair;
using nf4::pack_nf4_codes;
using nf4::unpack_nf4_codes;
using nf4::quantize_nf4;
using nf4::quantize_nf4_matrix;
using nf4::quantize_absmax_scales;
using nf4::restore_absmax_scale;
using nf4::restore_absmax_scales;
using nf4::quantize_nf4_double;
using nf4::quantize_nf4_double_matrix;
using nf4::dequantize_double_nf4;
using nf4::matmul_nf4;
using nf4::matmul_float;
using nf4::build_compression_stats;
using nf4::format_compression_stats;
using nf4::mean_squared_error;
using nf4::max_abs_error;
using nf4::all_finite;
