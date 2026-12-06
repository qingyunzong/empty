#include "nf4/nf4.hpp"

#include <cmath>
#include <iostream>
#include <random>
#include <vector>

using namespace nf4;

namespace {

std::vector<float> generate_normal(std::size_t count, std::uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::normal_distribution<float> distribution(0.0F, 1.0F);
  std::vector<float> values(count);
  for (float& value : values) {
    value = distribution(rng);
  }
  return values;
}

void report_matmul_equivalence() {
  const std::size_t m = 16;
  const std::size_t k = 512;
  const std::size_t n = 128;
  const auto x = generate_normal(m * k, 0x51A7ULL);
  const auto weights = generate_normal(k * n, 0x4E4634ULL);
  const QuantizeOptions options{64, NibbleOrder::LowEvenHighOdd};

  const auto single = quantize_nf4_matrix(weights.data(), k, n, options);
  const auto fused = matmul_nf4(FloatMatrixView{x.data(), m, k}, single);
  const auto explicit_weights = single.dequantize();
  const auto explicit_output = matmul_float(
      FloatMatrixView{x.data(), m, k}, explicit_weights.data(), k, n);

  const auto doubled =
      quantize_nf4_double_matrix(weights.data(), k, n, options, 256);
  const auto fused_double =
      matmul_nf4(FloatMatrixView{x.data(), m, k}, doubled);
  const auto explicit_double_weights = dequantize_double_nf4(doubled);
  const auto explicit_double_output = matmul_float(
      FloatMatrixView{x.data(), m, k}, explicit_double_weights.data(), k, n);

  std::cout << "\nMatMul equivalence (X=[" << m << ',' << k
            << "], W_nf4=[" << k << ',' << n << "]):\n";
  std::cout << "  single max absolute error : "
            << max_abs_error(fused.data(), explicit_output.data(),
                            fused.size())
            << '\n';
  std::cout << "  double max absolute error : "
            << max_abs_error(fused_double.data(),
                            explicit_double_output.data(), fused_double.size())
            << '\n';
}

}  // namespace

int main() {
  const std::size_t parameter_count = 1U << 18;
  const auto weights = generate_normal(parameter_count, 20261207ULL);

  const auto single = quantize_nf4(weights.data(), parameter_count, {64});
  const auto reconstructed = single.dequantize();
  const double nf4_mse =
      mean_squared_error(weights.data(), reconstructed.data(), parameter_count);

  const auto doubled =
      quantize_nf4_double(weights.data(), parameter_count, {64}, 256);
  const auto single_stats = build_compression_stats(single);
  const auto double_stats =
      build_compression_stats(doubled.codes, &doubled.state);

  std::cout << "C++17 NF4 / Double-Q / Fused Dequant-MatMul report\n";
  std::cout << "normal weights: " << parameter_count
            << ", block_size=64, double_block_size=256\n";
  std::cout << "NF4 reconstruction MSE: " << std::scientific << nf4_mse
            << std::defaultfloat << '\n';
  std::cout << format_compression_stats(single_stats);
  std::cout << format_compression_stats(double_stats);

  report_matmul_equivalence();
  return 0;
}
