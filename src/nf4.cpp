#include "nf4/nf4.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace nf4 {

std::uint8_t nearest_nf4_code(float normalized_value) noexcept {
  std::uint8_t best_code = 0;
  float best_distance =
      std::fabs(normalized_value - NF4_TABLE[static_cast<std::size_t>(best_code)]);

  for (std::size_t code = 1; code < NF4_CODE_COUNT; ++code) {
    const float distance =
        std::fabs(normalized_value - NF4_TABLE[code]);
    if (distance < best_distance) {
      best_distance = distance;
      best_code = static_cast<std::uint8_t>(code);
    }
  }
  return best_code;
}

std::uint8_t NF4Tensor::code_at(std::size_t index) const {
  if (index >= parameter_count()) {
    throw std::out_of_range("nf4: weight index is out of range");
  }
  const std::size_t byte_index = index / 2U;
  if (byte_index >= packed.size()) {
    throw std::out_of_range("nf4: packed nibble is missing");
  }
  const auto pair = unpack_code_pair(packed[byte_index], nibble_order);
  return (index & 1U) == 0U ? pair.first : pair.second;
}

float NF4Tensor::dequantize_at(std::size_t index) const {
  if (block_size == 0) {
    throw std::invalid_argument("nf4: block size must be positive");
  }
  const std::size_t block_index = index / block_size;
  if (block_index >= scales.size()) {
    throw std::out_of_range("nf4: block scale is missing");
  }
  const std::uint8_t code = code_at(index);
  return NF4_TABLE[static_cast<std::size_t>(code & 0x0FU)] * scales[block_index];
}

std::vector<float> NF4Tensor::dequantize() const {
  std::vector<float> reconstructed(parameter_count());
  for (std::size_t index = 0; index < reconstructed.size(); ++index) {
    reconstructed[index] = dequantize_at(index);
  }
  return reconstructed;
}

NF4Tensor quantize_nf4(const float* weights, std::size_t count,
                       const QuantizeOptions& options) {
  if (options.block_size == 0) {
    throw std::invalid_argument("nf4: block size must be positive");
  }
  if (weights == nullptr && count != 0) {
    throw std::invalid_argument("nf4: null weight pointer");
  }

  NF4Tensor tensor;
  tensor.rows = 1;
  tensor.cols = count;
  tensor.block_size = options.block_size;
  tensor.nibble_order = options.nibble_order;

  const std::size_t block_count =
      (count + options.block_size - 1U) / options.block_size;
  tensor.scales.resize(block_count);
  std::vector<std::uint8_t> codes(count);

  for (std::size_t block = 0; block < block_count; ++block) {
    const std::size_t start = block * options.block_size;
    const std::size_t length =
        std::min(options.block_size, count - start);

    float absmax = 0.0F;
    for (std::size_t offset = 0; offset < length; ++offset) {
      absmax = std::fmax(absmax, std::fabs(weights[start + offset]));
    }
    tensor.scales[block] = absmax;

    for (std::size_t offset = 0; offset < length; ++offset) {
      const std::size_t index = start + offset;
      if (absmax == 0.0F) {
        codes[index] = 7U;
      } else {
        const float normalized = weights[index] / absmax;
        codes[index] = nearest_nf4_code(normalized);
      }
    }
  }

  tensor.packed =
      pack_nf4_codes(codes.data(), count, options.nibble_order);
  return tensor;
}

NF4Tensor quantize_nf4_matrix(const float* row_major_weights,
                               std::size_t rows, std::size_t cols,
                               const QuantizeOptions& options) {
  const std::size_t count = rows * cols;
  NF4Tensor tensor = quantize_nf4(row_major_weights, count, options);
  tensor.rows = rows;
  tensor.cols = cols;
  return tensor;
}

DoubleQuantState quantize_absmax_scales(
    const float* absmax_scales, std::size_t scale_count,
    std::size_t double_block_size) {
  if (double_block_size == 0) {
    throw std::invalid_argument("nf4: double block size must be positive");
  }
  if (absmax_scales == nullptr && scale_count != 0) {
    throw std::invalid_argument("nf4: null scale pointer");
  }

  DoubleQuantState state;
  state.double_block_size = double_block_size;
  state.q_absmax.resize(scale_count);
  state.restored_scales.resize(scale_count);

  const std::size_t group_count =
      (scale_count + double_block_size - 1U) / double_block_size;
  state.mean_offsets.resize(group_count);
  state.scale_steps.resize(group_count);

  for (std::size_t group = 0; group < group_count; ++group) {
    const std::size_t start = group * double_block_size;
    const std::size_t length =
        std::min(double_block_size, scale_count - start);

    double sum = 0.0;
    for (std::size_t offset = 0; offset < length; ++offset) {
      sum += static_cast<double>(absmax_scales[start + offset]);
    }
    const float mean_offset = static_cast<float>(sum / static_cast<double>(length));

    float centered_max = 0.0F;
    for (std::size_t offset = 0; offset < length; ++offset) {
      const float centered = absmax_scales[start + offset] - mean_offset;
      centered_max = std::fmax(centered_max, std::fabs(centered));
    }

    const float scale_step = centered_max > 0.0F
                                 ? centered_max / static_cast<float>(
                                       SECOND_LEVEL_SIGNED_MAX)
                                 : 0.0F;

    state.mean_offsets[group] = mean_offset;
    state.scale_steps[group] = scale_step;

    for (std::size_t offset = 0; offset < length; ++offset) {
      const std::size_t scale_index = start + offset;
      const float centered = absmax_scales[scale_index] - mean_offset;
      std::int32_t code = 0;

      if (scale_step > 0.0F) {
        const float scaled = centered / scale_step;
        long rounded = std::lround(scaled);
        rounded = std::clamp(
            rounded,
            static_cast<long>(-SECOND_LEVEL_SIGNED_MAX),
            static_cast<long>(SECOND_LEVEL_SIGNED_MAX));
        code = static_cast<std::int32_t>(rounded);
      }

      state.q_absmax[scale_index] = static_cast<std::int8_t>(code);
      const float restored_centered =
          static_cast<float>(state.q_absmax[scale_index]) * scale_step;
      state.restored_scales[scale_index] = mean_offset + restored_centered;
    }
  }

  return state;
}

float restore_absmax_scale(const DoubleQuantState& state,
                           std::size_t block_index) {
  if (state.double_block_size == 0) {
    throw std::invalid_argument("nf4: double block size must be positive");
  }
  if (block_index >= state.q_absmax.size()) {
    throw std::out_of_range("nf4: primary block index is out of range");
  }
  const std::size_t group = block_index / state.double_block_size;
  if (group >= state.mean_offsets.size() ||
      group >= state.scale_steps.size()) {
    throw std::out_of_range("nf4: second-level group is missing");
  }
  return state.mean_offsets[group] +
         static_cast<float>(state.q_absmax[block_index]) *
             state.scale_steps[group];
}

std::vector<float> restore_absmax_scales(const DoubleQuantState& state) {
  std::vector<float> scales(state.q_absmax.size());
  for (std::size_t index = 0; index < scales.size(); ++index) {
    scales[index] = restore_absmax_scale(state, index);
  }
  return scales;
}

DoubleQuantizedNF4 quantize_nf4_double(
    const float* weights, std::size_t count,
    const QuantizeOptions& options, std::size_t double_block_size) {
  NF4Tensor codes = quantize_nf4(weights, count, options);
  DoubleQuantState state = quantize_absmax_scales(
      codes.scales.data(), codes.scales.size(), double_block_size);
  codes.scales = state.restored_scales;
  return DoubleQuantizedNF4{std::move(codes), std::move(state)};
}

DoubleQuantizedNF4 quantize_nf4_double_matrix(
    const float* row_major_weights, std::size_t rows, std::size_t cols,
    const QuantizeOptions& options, std::size_t double_block_size) {
  DoubleQuantizedNF4 quantized = quantize_nf4_double(
      row_major_weights, rows * cols, options, double_block_size);
  quantized.codes.rows = rows;
  quantized.codes.cols = cols;
  return quantized;
}

std::vector<float> dequantize_double_nf4(
    const DoubleQuantizedNF4& quantized) {
  const NF4Tensor& codes = quantized.codes;
  if (codes.block_size == 0) {
    throw std::invalid_argument("nf4: block size must be positive");
  }
  std::vector<float> reconstructed(codes.parameter_count());
  for (std::size_t index = 0; index < reconstructed.size(); ++index) {
    const std::size_t primary_block = index / codes.block_size;
    const float scale =
        restore_absmax_scale(quantized.state, primary_block);
    const std::uint8_t code = codes.code_at(index);
    reconstructed[index] =
        NF4_TABLE[static_cast<std::size_t>(code & 0x0FU)] * scale;
  }
  return reconstructed;
}

namespace {

struct BlockWeight {
  std::size_t row;
  std::size_t column;
  float value;
};

std::vector<float> fused_matmul_impl(const FloatMatrixView& x,
                                     const NF4Tensor& weights,
                                     const DoubleQuantState* double_state) {
  if (x.data == nullptr) {
    throw std::invalid_argument("nf4: null matrix pointer");
  }
  if (weights.block_size == 0) {
    throw std::invalid_argument("nf4: block size must be positive");
  }
  if (double_state != nullptr && double_state->double_block_size == 0) {
    throw std::invalid_argument("nf4: double block size must be positive");
  }
  if (x.rows == 0 || x.cols == 0 || weights.rows == 0 ||
      weights.cols == 0 || weights.rows != x.cols) {
    throw std::invalid_argument("nf4: matmul matrix shapes are incompatible");
  }
  if (x.stride() < x.cols) {
    throw std::invalid_argument("nf4: invalid X row stride");
  }

  const std::size_t m = x.rows;
  const std::size_t k = x.cols;
  const std::size_t n = weights.cols;
  const std::size_t total_weights = k * n;
  const std::size_t expected_blocks =
      (total_weights + weights.block_size - 1U) / weights.block_size;

  if (weights.parameter_count() != total_weights ||
      weights.scales.size() != expected_blocks) {
    throw std::invalid_argument("nf4: NF4 tensor shape or scale count is invalid");
  }
  if (double_state != nullptr) {
    if (double_state->q_absmax.size() != expected_blocks ||
        double_state->mean_offsets.size() !=
            (expected_blocks + double_state->double_block_size - 1U) /
                double_state->double_block_size ||
        double_state->scale_steps.size() !=
            double_state->mean_offsets.size()) {
      throw std::invalid_argument("nf4: double quantization state is invalid");
    }
  }

  std::vector<float> output(m * n, 0.0F);
  std::vector<BlockWeight> block_weights;

  for (std::size_t block = 0; block < expected_blocks; ++block) {
    const std::size_t start = block * weights.block_size;
    const std::size_t length =
        std::min(weights.block_size, total_weights - start);
    block_weights.resize(length);

    const float scale = double_state == nullptr
                             ? weights.scales[block]
                             : restore_absmax_scale(*double_state, block);

    for (std::size_t offset = 0; offset < length; ++offset) {
      const std::size_t linear_index = start + offset;
      const std::uint8_t code = weights.code_at(linear_index);
      block_weights[offset] = {
          linear_index / n,
          linear_index % n,
          NF4_TABLE[static_cast<std::size_t>(code & 0x0FU)] * scale,
      };
    }

    for (std::size_t row = 0; row < m; ++row) {
      const float* x_row = x.data + row * x.stride();
      float* output_row = output.data() + row * n;
      for (const BlockWeight& weight : block_weights) {
        output_row[weight.column] += x_row[weight.row] * weight.value;
      }
    }
  }

  return output;
}

}  // namespace

std::vector<float> matmul_nf4(const FloatMatrixView& x,
                              const NF4Tensor& w_nf4) {
  return fused_matmul_impl(x, w_nf4, nullptr);
}

std::vector<float> matmul_nf4(const FloatMatrixView& x,
                              const DoubleQuantizedNF4& w_nf4) {
  return fused_matmul_impl(x, w_nf4.codes, &w_nf4.state);
}

std::vector<float> matmul_nf4(const std::vector<float>& x, std::size_t m,
                              std::size_t k, const NF4Tensor& w_nf4) {
  if (m == 0 || k == 0 || x.size() < m * k) {
    throw std::invalid_argument("nf4: X vector shape is invalid");
  }
  return matmul_nf4(FloatMatrixView{x.data(), m, k}, w_nf4);
}

std::vector<float> matmul_nf4(const std::vector<float>& x, std::size_t m,
                              std::size_t k,
                              const DoubleQuantizedNF4& w_nf4) {
  if (m == 0 || k == 0 || x.size() < m * k) {
    throw std::invalid_argument("nf4: X vector shape is invalid");
  }
  return matmul_nf4(FloatMatrixView{x.data(), m, k}, w_nf4);
}

std::vector<float> matmul_nf4(const std::vector<float>& x,
                              const NF4Tensor& w_nf4) {
  if (w_nf4.rows == 0 || x.size() % w_nf4.rows != 0U) {
    throw std::invalid_argument("nf4: X size is incompatible with W rows");
  }
  const std::size_t m = x.size() / w_nf4.rows;
  return matmul_nf4(FloatMatrixView{x.data(), m, w_nf4.rows}, w_nf4);
}

std::vector<float> matmul_nf4(const std::vector<float>& x,
                              const DoubleQuantizedNF4& w_nf4) {
  if (w_nf4.codes.rows == 0 || x.size() % w_nf4.codes.rows != 0U) {
    throw std::invalid_argument("nf4: X size is incompatible with W rows");
  }
  const std::size_t m = x.size() / w_nf4.codes.rows;
  return matmul_nf4(FloatMatrixView{x.data(), m, w_nf4.codes.rows}, w_nf4);
}

std::vector<float> matmul_nf4(const float* x, std::size_t m,
                              const NF4Tensor& w_nf4) {
  if (x == nullptr || m == 0 || w_nf4.rows == 0) {
    throw std::invalid_argument("nf4: raw X matmul arguments are invalid");
  }
  return matmul_nf4(FloatMatrixView{x, m, w_nf4.rows}, w_nf4);
}

std::vector<float> matmul_float(const FloatMatrixView& x,
                                const float* w_row_major, std::size_t k,
                                std::size_t n) {
  if (x.data == nullptr || w_row_major == nullptr) {
    throw std::invalid_argument("nf4: null matrix pointer");
  }
  if (x.rows == 0 || x.cols == 0 || k == 0 || n == 0 || x.cols != k ||
      x.stride() < k) {
    throw std::invalid_argument("nf4: float matmul shapes are incompatible");
  }

  std::vector<float> output(x.rows * n, 0.0F);
  for (std::size_t row = 0; row < x.rows; ++row) {
    const float* x_row = x.data + row * x.stride();
    float* output_row = output.data() + row * n;
    for (std::size_t reduction = 0; reduction < k; ++reduction) {
      const float x_value = x_row[reduction];
      const float* weight_row = w_row_major + reduction * n;
      for (std::size_t column = 0; column < n; ++column) {
        output_row[column] += x_value * weight_row[column];
      }
    }
  }
  return output;
}

CompressionStats build_compression_stats(const NF4Tensor& w_nf4,
                                         const DoubleQuantState* double_state) {
  CompressionStats stats;
  stats.parameters = w_nf4.parameter_count();
  stats.primary_blocks = w_nf4.block_count();
  stats.packed_bytes = w_nf4.packed.size();
  stats.code_payload_bits = stats.parameters * 4U;
  stats.packed_code_bits = stats.packed_bytes * 8U;
  stats.single_scale_bits = stats.primary_blocks * 32U;
  stats.single_total_bits = stats.packed_code_bits + stats.single_scale_bits;

  const double parameter_count = static_cast<double>(stats.parameters);
  if (stats.parameters != 0) {
    const double fp32_bits = parameter_count * 32.0;
    stats.single_bits_per_parameter =
        static_cast<double>(stats.single_total_bits) / parameter_count;
    stats.single_fp32_compression_ratio =
        fp32_bits / static_cast<double>(stats.single_total_bits);
    stats.single_metadata_bits_per_parameter =
        static_cast<double>(stats.single_scale_bits) / parameter_count;
  }

  if (double_state != nullptr) {
    stats.double_scale_code_count = double_state->q_absmax.size();
    stats.double_groups = double_state->mean_offsets.size();
    stats.double_scale_code_bits = stats.double_scale_code_count * 8U;
    stats.double_offset_bits = stats.double_groups * 32U;
    stats.double_step_bits = stats.double_groups * 32U;
    stats.double_metadata_bits = stats.double_scale_code_bits +
                                 stats.double_offset_bits +
                                 stats.double_step_bits;
    stats.double_total_bits = stats.packed_code_bits +
                               stats.double_metadata_bits;

    if (stats.parameters != 0) {
      const double fp32_bits = parameter_count * 32.0;
      stats.double_bits_per_parameter =
          static_cast<double>(stats.double_total_bits) / parameter_count;
      stats.double_fp32_compression_ratio =
          fp32_bits / static_cast<double>(stats.double_total_bits);
      stats.double_metadata_bits_per_parameter =
          static_cast<double>(stats.double_metadata_bits) / parameter_count;
      stats.paper_qlora_metadata_bits_per_parameter =
          static_cast<double>(stats.double_scale_code_bits +
                              stats.double_step_bits) /
          parameter_count;
    }
  }

  return stats;
}

std::string format_compression_stats(const CompressionStats& stats) {
  std::ostringstream output;
  output << std::fixed << std::setprecision(6);
  output << "NF4 compression accounting\n";
  output << "  parameters                 : " << stats.parameters << '\n';
  output << "  primary blocks             : " << stats.primary_blocks << '\n';
  output << "  packed code bytes          : " << stats.packed_bytes << '\n';
  output << "  single total bits          : " << stats.single_total_bits << '\n';
  output << "  single bits/parameter      : "
         << stats.single_bits_per_parameter << '\n';
  output << "  single FP32 ratio         : "
         << stats.single_fp32_compression_ratio << "x\n";
  output << "  single metadata bits/param: "
         << stats.single_metadata_bits_per_parameter << '\n';

  if (stats.double_total_bits != 0 || stats.double_groups != 0) {
    output << "  double scale codes         : "
           << stats.double_scale_code_count << '\n';
    output << "  double groups              : " << stats.double_groups << '\n';
    output << "  double total bits          : " << stats.double_total_bits << '\n';
    output << "  double bits/parameter      : "
           << stats.double_bits_per_parameter << '\n';
    output << "  double FP32 ratio          : "
           << stats.double_fp32_compression_ratio << "x\n";
    output << "  double metadata bits/param : "
           << stats.double_metadata_bits_per_parameter << '\n';
    output << "  paper-like DQ metadata bpp : "
           << stats.paper_qlora_metadata_bits_per_parameter << '\n';
  }
  return output.str();
}

double mean_squared_error(const float* expected, const float* actual,
                          std::size_t count) {
  if (expected == nullptr || actual == nullptr) {
    throw std::invalid_argument("nf4: null MSE pointer");
  }
  if (count == 0) {
    return 0.0;
  }
  double sum = 0.0;
  for (std::size_t index = 0; index < count; ++index) {
    const double difference =
        static_cast<double>(expected[index]) - static_cast<double>(actual[index]);
    sum += difference * difference;
  }
  return sum / static_cast<double>(count);
}

double max_abs_error(const float* expected, const float* actual,
                     std::size_t count) {
  if (expected == nullptr || actual == nullptr) {
    throw std::invalid_argument("nf4: null error pointer");
  }
  double maximum = 0.0;
  for (std::size_t index = 0; index < count; ++index) {
    const double difference = std::fabs(
        static_cast<double>(expected[index]) - static_cast<double>(actual[index]));
    maximum = std::max(maximum, difference);
  }
  return maximum;
}

bool all_finite(const float* values, std::size_t count) noexcept {
  if (values == nullptr) {
    return count == 0;
  }
  for (std::size_t index = 0; index < count; ++index) {
    if (!std::isfinite(values[index])) {
      return false;
    }
  }
  return true;
}

}  // namespace nf4
