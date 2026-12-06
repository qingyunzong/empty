#include "nf4/nf4.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace nf4;

namespace {

int failure_count = 0;
int check_count = 0;

void report_failure(const char* file, int line, const std::string& message) {
  ++failure_count;
  std::cerr << "FAILED " << file << ':' << line << ' ' << message << '\n';
}

#define CHECK(condition)                                                     \
  do {                                                                       \
    ++check_count;                                                           \
    if (!(condition)) {                                                     \
      report_failure(__FILE__, __LINE__, "CHECK(" #condition ")");          \
    }                                                                        \
  } while (0)

template <typename Actual, typename Expected>
void check_near(const char* file, int line, Actual actual, Expected expected,
                double tolerance) {
  ++check_count;
  const double actual_value = static_cast<double>(actual);
  const double expected_value = static_cast<double>(expected);
  if (!std::isfinite(actual_value) ||
      std::fabs(actual_value - expected_value) > tolerance) {
    report_failure(file, line,
                   "CHECK_NEAR actual=" + std::to_string(actual_value) +
                       " expected=" + std::to_string(expected_value) +
                       " tolerance=" + std::to_string(tolerance));
  }
}

#define CHECK_NEAR(actual, expected, tolerance)                              \
  check_near(__FILE__, __LINE__, (actual), (expected), (tolerance))

std::vector<float> make_normal_vector(std::size_t count, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::normal_distribution<float> distribution(0.0F, 1.0F);
  std::vector<float> values(count);
  for (float& value : values) {
    value = distribution(rng);
  }
  return values;
}

std::array<float, NF4_CODE_COUNT> uniform_linear_table() {
  std::array<float, NF4_CODE_COUNT> table{};
  for (std::size_t index = 0; index < NF4_CODE_COUNT; ++index) {
    table[index] = -1.0F + 2.0F * static_cast<float>(index) / 15.0F;
  }
  return table;
}

std::array<float, NF4_CODE_COUNT> fp4_e2m1_normalized_table() {
  std::vector<float> values;
  values.reserve(NF4_CODE_COUNT);
  for (int sign = 0; sign < 2; ++sign) {
    for (int exponent = 0; exponent < 4; ++exponent) {
      for (int mantissa = 0; mantissa < 2; ++mantissa) {
        float magnitude;
        if (exponent == 0) {
          magnitude = static_cast<float>(mantissa) / 2.0F;
        } else {
          magnitude = (1.0F + static_cast<float>(mantissa) / 2.0F) *
                       std::ldexp(1.0F, exponent - 1);
        }
        values.push_back(sign == 0 ? magnitude : -magnitude);
      }
    }
  }

  std::sort(values.begin(), values.end());
  float maximum = 0.0F;
  for (float value : values) {
    maximum = std::fmax(maximum, std::fabs(value));
  }
  for (float& value : values) {
    value /= maximum;
  }

  std::array<float, NF4_CODE_COUNT> table{};
  for (std::size_t index = 0; index < NF4_CODE_COUNT; ++index) {
    table[index] = values[index];
  }
  return table;
}

std::uint8_t nearest_table_code(float normalized_value,
                                 const std::array<float, NF4_CODE_COUNT>& table) {
  std::uint8_t best = 0;
  float best_distance =
      std::fabs(normalized_value - table[static_cast<std::size_t>(best)]);
  for (std::size_t index = 1; index < NF4_CODE_COUNT; ++index) {
    const float distance = std::fabs(normalized_value - table[index]);
    if (distance < best_distance) {
      best_distance = distance;
      best = static_cast<std::uint8_t>(index);
    }
  }
  return best;
}

double table_quantization_mse(
    const std::vector<float>& weights, std::size_t block_size,
    const std::array<float, NF4_CODE_COUNT>& table) {
  double squared_error_sum = 0.0;
  const std::size_t block_count =
      (weights.size() + block_size - 1U) / block_size;

  for (std::size_t block = 0; block < block_count; ++block) {
    const std::size_t start = block * block_size;
    const std::size_t length =
        std::min(block_size, weights.size() - start);
    float absmax = 0.0F;
    for (std::size_t offset = 0; offset < length; ++offset) {
      absmax = std::fmax(absmax, std::fabs(weights[start + offset]));
    }

    for (std::size_t offset = 0; offset < length; ++offset) {
      const float original = weights[start + offset];
      const float normalized =
          absmax == 0.0F ? 0.0F : original / absmax;
      const std::uint8_t code = nearest_table_code(normalized, table);
      const float reconstructed =
          table[static_cast<std::size_t>(code)] * absmax;
      const double error =
          static_cast<double>(original) - static_cast<double>(reconstructed);
      squared_error_sum += error * error;
    }
  }

  return squared_error_sum / static_cast<double>(weights.size());
}

double signed_int4_quantization_mse(const std::vector<float>& weights,
                                    std::size_t block_size) {
  double squared_error_sum = 0.0;
  const std::size_t block_count =
      (weights.size() + block_size - 1U) / block_size;

  for (std::size_t block = 0; block < block_count; ++block) {
    const std::size_t start = block * block_size;
    const std::size_t length =
        std::min(block_size, weights.size() - start);
    float absmax = 0.0F;
    for (std::size_t offset = 0; offset < length; ++offset) {
      absmax = std::fmax(absmax, std::fabs(weights[start + offset]));
    }
    if (absmax == 0.0F) {
      continue;
    }

    const float step = absmax / 8.0F;
    for (std::size_t offset = 0; offset < length; ++offset) {
      const float original = weights[start + offset];
      long code = std::lround(original / step);
      code = std::clamp(code, -8L, 7L);
      const float reconstructed = static_cast<float>(code) * step;
      const double error =
          static_cast<double>(original) - static_cast<double>(reconstructed);
      squared_error_sum += error * error;
    }
  }

  return squared_error_sum / static_cast<double>(weights.size());
}

void test_standard_nf4_table_and_nibbles() {
  std::cout << "[test] standard NF4 table and nibble packing\n";

  CHECK(NF4_TABLE.size() == NF4_CODE_COUNT);
  CHECK(NF4_TABLE[0] == -1.0F);
  CHECK(NF4_TABLE[NF4_CODE_COUNT - 1] == 1.0F);
  CHECK(NF4_TABLE[7] == 0.0F);

  std::size_t negative_count = 0;
  std::size_t positive_count = 0;
  for (std::size_t index = 0; index < NF4_CODE_COUNT; ++index) {
    if (NF4_TABLE[index] < 0.0F) {
      ++negative_count;
    } else if (NF4_TABLE[index] > 0.0F) {
      ++positive_count;
    }
    if (index > 0) {
      CHECK(NF4_TABLE[index - 1] < NF4_TABLE[index]);
    }
    CHECK(nearest_nf4_code(NF4_TABLE[index]) ==
          static_cast<std::uint8_t>(index));
  }
  CHECK(negative_count == 7U);
  CHECK(positive_count == 8U);
  CHECK_NEAR(NF4_TABLE[6], -0.10184620320796967F, 1.0e-7);
  CHECK_NEAR(NF4_TABLE[13], 0.6961928009986877F, 1.0e-7);
  CHECK_NEAR(NF4_TABLE[14], 0.8482443690300F, 1.0e-7);

  CHECK(pack_code_pair(1U, 2U, NibbleOrder::LowEvenHighOdd) == 0x21U);
  CHECK(pack_code_pair(1U, 2U, NibbleOrder::HighEvenLowOdd) == 0x12U);

  const auto low_pair =
      unpack_code_pair(0x21U, NibbleOrder::LowEvenHighOdd);
  CHECK(low_pair.first == 1U);
  CHECK(low_pair.second == 2U);
  const auto high_pair =
      unpack_code_pair(0x12U, NibbleOrder::HighEvenLowOdd);
  CHECK(high_pair.first == 1U);
  CHECK(high_pair.second == 2U);

  const std::vector<std::uint8_t> codes{1U, 2U, 3U, 15U};
  const auto low_packed =
      pack_nf4_codes(codes.data(), codes.size(),
                     NibbleOrder::LowEvenHighOdd);
  CHECK(low_packed.size() == 2U);
  CHECK(low_packed[0] == 0x21U);
  CHECK(low_packed[1] == 0xF3U);
  const auto low_decoded =
      unpack_nf4_codes(low_packed, codes.size(),
                       NibbleOrder::LowEvenHighOdd);
  CHECK(low_decoded == codes);

  const std::vector<std::uint8_t> odd_codes{1U, 2U, 3U};
  const auto high_packed =
      pack_nf4_codes(odd_codes.data(), odd_codes.size(),
                     NibbleOrder::HighEvenLowOdd);
  CHECK(high_packed.size() == 2U);
  CHECK(high_packed[0] == 0x12U);
  CHECK(high_packed[1] == 0x30U);
  const auto high_decoded =
      unpack_nf4_codes(high_packed, odd_codes.size(),
                       NibbleOrder::HighEvenLowOdd);
  CHECK(high_decoded == odd_codes);
}

void test_tail_blocks_and_exact_endpoints() {
  std::cout << "[test] non-multiple block tails and endpoints\n";

  const std::vector<float> one_positive{42.0F};
  const auto positive_tail =
      quantize_nf4(one_positive.data(), one_positive.size(), {64});
  CHECK(positive_tail.block_count() == 1U);
  CHECK(positive_tail.scales.size() == 1U);
  CHECK(positive_tail.packed.size() == 1U);
  CHECK(positive_tail.scales[0] == 42.0F);
  CHECK(positive_tail.code_at(0) == 15U);
  CHECK(positive_tail.dequantize_at(0) == 42.0F);

  const std::vector<float> one_negative{-42.0F};
  const auto negative_tail =
      quantize_nf4(one_negative.data(), one_negative.size(), {64});
  CHECK(negative_tail.code_at(0) == 0U);
  CHECK(negative_tail.dequantize_at(0) == -42.0F);

  const std::vector<float> values = make_normal_vector(137, 0x123456789ULL);
  for (NibbleOrder order :
       {NibbleOrder::LowEvenHighOdd, NibbleOrder::HighEvenLowOdd}) {
    const auto quantized = quantize_nf4(values.data(), values.size(),
                                        {64, order});
    CHECK(quantized.block_count() == 3U);
    CHECK(quantized.scales.size() == 3U);
    CHECK(quantized.packed.size() == 69U);
    const auto codes =
        unpack_nf4_codes(quantized.packed, values.size(), order);
    CHECK(codes.size() == values.size());
    const auto reconstructed = quantized.dequantize();
    CHECK(reconstructed.size() == values.size());
    CHECK(all_finite(reconstructed.data(), reconstructed.size()));
  }

  const std::vector<float> small_blocks = make_normal_vector(23, 0xABCDEFULL);
  const auto small_block =
      quantize_nf4(small_blocks.data(), small_blocks.size(), {7});
  CHECK(small_block.block_count() == 4U);
  CHECK(small_block.scales.size() == 4U);
  CHECK(small_block.packed.size() == 12U);
  CHECK(all_finite(small_block.dequantize().data(), small_blocks.size()));
}

void test_zero_blocks_and_extreme_outliers() {
  std::cout << "[test] zero blocks and extreme outlier tails\n";

  std::vector<float> mixed_zero(128, 1.0F);
  for (std::size_t index = 0; index < 64; ++index) {
    mixed_zero[index] = 0.0F;
  }
  const auto zero_first =
      quantize_nf4(mixed_zero.data(), mixed_zero.size(), {64});
  CHECK(zero_first.scales[0] == 0.0F);
  for (std::size_t index = 0; index < 64; ++index) {
    CHECK(zero_first.code_at(index) == 7U);
  }
  const auto zero_first_decoded = zero_first.dequantize();
  CHECK(all_finite(zero_first_decoded.data(), zero_first_decoded.size()));
  for (std::size_t index = 0; index < 64; ++index) {
    CHECK(zero_first_decoded[index] == 0.0F);
  }

  std::vector<float> all_zero(100, 0.0F);
  const auto all_zero_matrix =
      quantize_nf4_matrix(all_zero.data(), 10U, 10U, {64});
  CHECK(all_zero_matrix.scales.size() == 2U);
  const auto zero_x = make_normal_vector(4U * 10U, 4242ULL);
  const auto zero_y =
      matmul_nf4(FloatMatrixView{zero_x.data(), 4U, 10U}, all_zero_matrix);
  CHECK(zero_y.size() == 40U);
  CHECK(all_finite(zero_y.data(), zero_y.size()));
  for (float value : zero_y) {
    CHECK(value == 0.0F);
  }

  std::vector<float> outliers(67, 0.01F);
  outliers[0] = 1.0e30F;
  outliers[64] = 1.0e30F;
  outliers[65] = -1.0e30F;
  outliers[66] = 2.0F;
  auto outlier_quantized =
      quantize_nf4(outliers.data(), outliers.size(), {64});
  const auto outlier_decoded = outlier_quantized.dequantize();
  CHECK(all_finite(outlier_decoded.data(), outlier_decoded.size()));
  CHECK(outlier_quantized.scales[0] == 1.0e30F);
  CHECK(outlier_quantized.scales[1] == 1.0e30F);
  CHECK(outlier_quantized.code_at(0) == 15U);
  CHECK(outlier_quantized.code_at(64) == 15U);
  CHECK(outlier_quantized.code_at(65) == 0U);
  CHECK(outlier_decoded[0] == 1.0e30F);
  CHECK(outlier_decoded[64] == 1.0e30F);
  CHECK(outlier_decoded[65] == -1.0e30F);

  outlier_quantized.rows = 67;
  outlier_quantized.cols = 1;
  std::vector<float> outlier_x(2U * 67U, 0.1F);
  const auto outlier_y = matmul_nf4(
      FloatMatrixView{outlier_x.data(), 2U, 67U}, outlier_quantized);
  CHECK(outlier_y.size() == 2U);
  CHECK(all_finite(outlier_y.data(), outlier_y.size()));

  std::vector<float> float_max_tail(65, 0.0F);
  float_max_tail[64] = std::numeric_limits<float>::max();
  auto max_quantized =
      quantize_nf4(float_max_tail.data(), float_max_tail.size(), {64});
  max_quantized.rows = 65;
  max_quantized.cols = 1;
  std::vector<float> max_x(65, 0.0F);
  max_x[64] = 1.0F;
  const auto max_y =
      matmul_nf4(FloatMatrixView{max_x.data(), 1U, 65U}, max_quantized);
  CHECK(max_y.size() == 1U);
  CHECK(std::isfinite(max_y[0]));
  CHECK(max_y[0] == std::numeric_limits<float>::max());
}

void test_nf4_mse_advantage() {
  std::cout << "[test] NF4 reconstruction MSE advantage\n";

  const std::size_t count = 1U << 20;
  const auto weights = make_normal_vector(count, 20261207ULL);
  const auto nf4_tensor =
      quantize_nf4(weights.data(), weights.size(), {64});
  const auto nf4_reconstructed = nf4_tensor.dequantize();
  const double mse_nf4 =
      mean_squared_error(weights.data(), nf4_reconstructed.data(), count);

  const auto uniform_table = uniform_linear_table();
  const auto fp4_table = fp4_e2m1_normalized_table();
  const double mse_uniform_linear =
      table_quantization_mse(weights, 64, uniform_table);
  const double mse_signed_int4 = signed_int4_quantization_mse(weights, 64);
  const double mse_fp4 = table_quantization_mse(weights, 64, fp4_table);

  std::cout << std::scientific << std::setprecision(6);
  std::cout << "  MSE NF4          = " << mse_nf4 << '\n';
  std::cout << "  MSE uniform lin  = " << mse_uniform_linear << '\n';
  std::cout << "  MSE signed INT4   = " << mse_signed_int4 << '\n';
  std::cout << "  MSE normalized FP4= " << mse_fp4 << '\n';
  std::cout << std::defaultfloat << std::setprecision(6);

  CHECK(mse_nf4 < 0.90 * mse_uniform_linear);
  CHECK(mse_nf4 < 0.90 * mse_signed_int4);
  CHECK(mse_nf4 < 0.85 * mse_fp4);
  CHECK(std::isfinite(mse_nf4));
}

void test_fused_matmul_equivalence() {
  std::cout << "[test] fused Dequant-MatMul equivalence\n";

  const std::size_t m = 24;
  const std::size_t k = 256;
  const std::size_t n = 96;
  const auto x = make_normal_vector(m * k, 918273ULL);
  const auto weights = make_normal_vector(k * n, 556677ULL);
  const QuantizeOptions options{64, NibbleOrder::LowEvenHighOdd};

  const auto single =
      quantize_nf4_matrix(weights.data(), k, n, options);
  const auto fused_single =
      matmul_nf4(FloatMatrixView{x.data(), m, k}, single);
  const auto single_dequantized = single.dequantize();
  const auto reference_single = matmul_float(
      FloatMatrixView{x.data(), m, k}, single_dequantized.data(), k, n);
  const double single_error = max_abs_error(
      fused_single.data(), reference_single.data(), fused_single.size());
  std::cout << "  single fused-vs-dequantized max abs error = "
            << single_error << '\n';
  CHECK(single_error < 1.0e-6);
  CHECK(all_finite(fused_single.data(), fused_single.size()));

  const auto vector_fused = matmul_nf4(x, m, k, single);
  CHECK(max_abs_error(vector_fused.data(), fused_single.data(),
                      vector_fused.size()) == 0.0);
  const auto inferred_single = matmul_nf4(x, single);
  CHECK(max_abs_error(inferred_single.data(), fused_single.data(),
                      inferred_single.size()) == 0.0);

  const auto doubled =
      quantize_nf4_double_matrix(weights.data(), k, n, options, 256);
  const auto fused_double =
      matmul_nf4(FloatMatrixView{x.data(), m, k}, doubled);
  const auto double_dequantized = dequantize_double_nf4(doubled);
  const auto reference_double = matmul_float(
      FloatMatrixView{x.data(), m, k}, double_dequantized.data(), k, n);
  const double double_error = max_abs_error(
      fused_double.data(), reference_double.data(), fused_double.size());
  std::cout << "  double fused-vs-dequantized max abs error = "
            << double_error << '\n';
  CHECK(double_error < 1.0e-6);
  CHECK(all_finite(fused_double.data(), fused_double.size()));
  const auto inferred_double = matmul_nf4(x, doubled);
  CHECK(max_abs_error(inferred_double.data(), fused_double.data(),
                      inferred_double.size()) == 0.0);

  const double scale_mse = mean_squared_error(
      single.scales.data(), doubled.state.restored_scales.data(),
      single.scales.size());
  const double double_output_difference = max_abs_error(
      fused_single.data(), fused_double.data(), fused_single.size());
  std::cout << "  second-level scale MSE = " << scale_mse << '\n';
  std::cout << "  single-vs-double fused output max diff = "
            << double_output_difference << '\n';
  CHECK(scale_mse < 1.0e-4);
  CHECK(std::isfinite(double_output_difference));

  const auto stats_single = build_compression_stats(single);
  const auto stats_double =
      build_compression_stats(doubled.codes, &doubled.state);
  CHECK_NEAR(stats_single.single_bits_per_parameter, 4.5, 1.0e-12);
  CHECK(stats_double.double_groups == 2U);
  CHECK_NEAR(stats_double.double_metadata_bits_per_parameter,
             static_cast<double>(8U * 384U + 64U * 2U) /
                 static_cast<double>(k * n),
             1.0e-12);
}

void test_compression_bit_accounting() {
  std::cout << "[test] exact compression accounting\n";

  const std::size_t parameter_count = 65536;
  const std::vector<float> weights(parameter_count, 0.1F);
  const auto single = quantize_nf4(weights.data(), parameter_count, {64});
  const auto doubled =
      quantize_nf4_double(weights.data(), parameter_count, {64}, 256);

  const auto single_stats = build_compression_stats(single);
  const auto double_stats =
      build_compression_stats(doubled.codes, &doubled.state);

  CHECK(single_stats.packed_bytes == parameter_count / 2U);
  CHECK(single_stats.primary_blocks == 1024U);
  CHECK(single_stats.single_total_bits ==
        4U * parameter_count + 32U * 1024U);
  CHECK_NEAR(single_stats.single_bits_per_parameter, 4.5, 1.0e-12);
  CHECK_NEAR(single_stats.single_fp32_compression_ratio,
             32.0 / 4.5, 1.0e-12);
  CHECK_NEAR(single_stats.single_metadata_bits_per_parameter, 0.5, 1.0e-12);

  CHECK(double_stats.double_scale_code_count == 1024U);
  CHECK(double_stats.double_groups == 4U);
  CHECK(double_stats.double_total_bits ==
        4U * parameter_count + 8U * 1024U + 64U * 4U);
  CHECK_NEAR(double_stats.double_bits_per_parameter, 4.12890625, 1.0e-12);
  CHECK_NEAR(double_stats.double_fp32_compression_ratio,
             32.0 / 4.12890625, 1.0e-10);
  CHECK_NEAR(double_stats.double_metadata_bits_per_parameter,
             0.12890625, 1.0e-12);
  CHECK_NEAR(double_stats.paper_qlora_metadata_bits_per_parameter,
             0.126953125, 1.0e-12);

  std::cout << format_compression_stats(single_stats);
  std::cout << format_compression_stats(double_stats);
}

void test_random_shape_property() {
  std::cout << "[test] randomized shapes, block sizes and orders\n";

  for (std::size_t case_index = 0; case_index < 24; ++case_index) {
    const std::size_t m = 1U + case_index % 5U;
    const std::size_t k = 1U + (case_index * 7U) % 13U;
    const std::size_t n = 1U + (case_index * 11U) % 17U;
    const std::size_t block_size = 1U + case_index % 7U;
    const std::size_t double_block_size = 1U + case_index % 5U;
    const NibbleOrder order =
        case_index % 2U == 0U ? NibbleOrder::LowEvenHighOdd
                               : NibbleOrder::HighEvenLowOdd;

    const auto x = make_normal_vector(m * k, 1000ULL + case_index);
    const auto weights = make_normal_vector(k * n, 2000ULL + case_index);
    const QuantizeOptions options{block_size, order};

    const auto single =
        quantize_nf4_matrix(weights.data(), k, n, options);
    CHECK(single.packed.size() == (k * n + 1U) / 2U);
    CHECK(single.scales.size() ==
          (k * n + block_size - 1U) / block_size);

    const auto fused = matmul_nf4(FloatMatrixView{x.data(), m, k}, single);
    const auto dequantized = single.dequantize();
    const auto reference = matmul_float(
        FloatMatrixView{x.data(), m, k}, dequantized.data(), k, n);
    const double error =
        max_abs_error(fused.data(), reference.data(), fused.size());
    CHECK(error < 1.0e-6);
    CHECK(all_finite(fused.data(), fused.size()));

    const auto doubled = quantize_nf4_double_matrix(
        weights.data(), k, n, options, double_block_size);
    const auto fused_double =
        matmul_nf4(FloatMatrixView{x.data(), m, k}, doubled);
    const auto double_dequantized = dequantize_double_nf4(doubled);
    const auto reference_double = matmul_float(
        FloatMatrixView{x.data(), m, k}, double_dequantized.data(), k, n);
    const double double_error = max_abs_error(
        fused_double.data(), reference_double.data(), fused_double.size());
    CHECK(double_error < 1.0e-6);
    CHECK(all_finite(fused_double.data(), fused_double.size()));
  }
}

}  // namespace

int main() {
  test_standard_nf4_table_and_nibbles();
  test_tail_blocks_and_exact_endpoints();
  test_zero_blocks_and_extreme_outliers();
  test_nf4_mse_advantage();
  test_fused_matmul_equivalence();
  test_compression_bit_accounting();
  test_random_shape_property();

  std::cout << "\n" << check_count << " checks, " << failure_count
            << " failures\n";
  return failure_count == 0 ? 0 : 1;
}
