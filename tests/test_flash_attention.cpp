#include "flash_attention/flash_attention.hpp"

#include <cmath>
#include <cstddef>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using flash_attention::AttentionOptions;
using flash_attention::MaskConfig;
using flash_attention::TileConfig;
using flash_attention::TileStats;

namespace {

constexpr double kRequiredTolerance = 1e-5;
constexpr double kAnalyticTolerance = 1e-8;

struct NaiveForwardResult {
  std::vector<double> output;
  std::vector<double> logsumexp;
};

struct NaiveBackwardResult {
  std::vector<double> dq;
  std::vector<double> dk;
  std::vector<double> dv;
  std::vector<double> d_row_sum;
};

struct Shape {
  int n_q;
  int n_kv;
  int head_dim;
};

double effective_scale(const AttentionOptions& options, int head_dim) {
  if (options.softmax_scale == 0.0) {
    return 1.0 / std::sqrt(static_cast<double>(head_dim));
  }
  return options.softmax_scale;
}

double max_abs_diff(const std::vector<double>& actual,
                    const std::vector<double>& expected) {
  double worst = 0.0;
  for (std::size_t i = 0; i < actual.size() && i < expected.size(); ++i) {
    worst = std::max(worst, std::fabs(actual[i] - expected[i]));
  }
  return worst;
}

double check_vector(const std::string& label,
                    const std::vector<double>& actual,
                    const std::vector<double>& expected,
                    double tolerance, int& failures) {
  const double error = max_abs_diff(actual, expected);
  if (error > tolerance) {
    std::cerr << "FAIL " << label << ": max_abs=" << std::scientific
              << std::setprecision(12) << error
              << " tolerance=" << std::setprecision(3) << tolerance
              << std::defaultfloat << '\n';
    ++failures;
  }
  return error;
}

template <class T>
bool all_finite(const std::vector<T>& values) {
  for (const T& value : values) {
    if (!std::isfinite(value)) {
      return false;
    }
  }
  return true;
}

std::vector<double> random_doubles(std::size_t count,
                                   std::mt19937_64& rng,
                                   double standard_deviation) {
  std::normal_distribution<double> distribution(0.0, standard_deviation);
  std::vector<double> values(count);
  for (double& value : values) {
    value = distribution(rng);
  }
  return values;
}

NaiveForwardResult naive_forward(const std::vector<double>& q,
                                 const std::vector<double>& k,
                                 const std::vector<double>& v, int n_q,
                                 int n_kv, int head_dim,
                                 const AttentionOptions& options) {
  const double scale = effective_scale(options, head_dim);
  const std::size_t width = static_cast<std::size_t>(head_dim);
  const double negative_infinity = -std::numeric_limits<double>::infinity();

  std::vector<double> scores(static_cast<std::size_t>(n_q) *
                             static_cast<std::size_t>(n_kv));
  for (int query = 0; query < n_q; ++query) {
    for (int key = 0; key < n_kv; ++key) {
      const std::size_t score_index =
          static_cast<std::size_t>(query) * static_cast<std::size_t>(n_kv) +
          static_cast<std::size_t>(key);
      if (!options.mask.allowed(query, key)) {
        scores[score_index] = negative_infinity;
        continue;
      }

      double dot_product = 0.0;
      for (int d = 0; d < head_dim; ++d) {
        dot_product += q[static_cast<std::size_t>(query) * width +
                        static_cast<std::size_t>(d)] *
                      k[static_cast<std::size_t>(key) * width +
                        static_cast<std::size_t>(d)];
      }
      scores[score_index] = dot_product * scale;
    }
  }

  NaiveForwardResult result;
  result.output.resize(static_cast<std::size_t>(n_q) * width);
  result.logsumexp.resize(static_cast<std::size_t>(n_q));
  std::vector<double> probability(static_cast<std::size_t>(n_kv));

  for (int query = 0; query < n_q; ++query) {
    double maximum = negative_infinity;
    for (int key = 0; key < n_kv; ++key) {
      if (options.mask.allowed(query, key)) {
        maximum = std::max(
            maximum,
            scores[static_cast<std::size_t>(query) *
                       static_cast<std::size_t>(n_kv) +
                   static_cast<std::size_t>(key)]);
      }
    }

    double denominator = 0.0;
    for (int key = 0; key < n_kv; ++key) {
      const std::size_t score_index =
          static_cast<std::size_t>(query) * static_cast<std::size_t>(n_kv) +
          static_cast<std::size_t>(key);
      if (!options.mask.allowed(query, key)) {
        probability[static_cast<std::size_t>(key)] = 0.0;
        continue;
      }
      probability[static_cast<std::size_t>(key)] =
          std::exp(scores[score_index] - maximum);
      denominator += probability[static_cast<std::size_t>(key)];
    }

    result.logsumexp[static_cast<std::size_t>(query)] =
        maximum + std::log(denominator);

    for (int d = 0; d < head_dim; ++d) {
      double value = 0.0;
      for (int key = 0; key < n_kv; ++key) {
        value += probability[static_cast<std::size_t>(key)] *
                 v[static_cast<std::size_t>(key) * width +
                   static_cast<std::size_t>(d)];
      }
      result.output[static_cast<std::size_t>(query) * width +
                    static_cast<std::size_t>(d)] = value / denominator;
    }
  }

  return result;
}

NaiveBackwardResult naive_backward(const std::vector<double>& q,
                                    const std::vector<double>& k,
                                    const std::vector<double>& v,
                                    const std::vector<double>& output,
                                    const std::vector<double>& logsumexp,
                                    const std::vector<double>& d_output,
                                    int n_q, int n_kv, int head_dim,
                                    const AttentionOptions& options) {
  const double scale = effective_scale(options, head_dim);
  const std::size_t width = static_cast<std::size_t>(head_dim);

  NaiveBackwardResult result;
  result.dq.assign(static_cast<std::size_t>(n_q) * width, 0.0);
  result.dk.assign(static_cast<std::size_t>(n_kv) * width, 0.0);
  result.dv.assign(static_cast<std::size_t>(n_kv) * width, 0.0);
  result.d_row_sum.assign(static_cast<std::size_t>(n_q), 0.0);

  for (int query = 0; query < n_q; ++query) {
    double row_sum = 0.0;
    for (int d = 0; d < head_dim; ++d) {
      row_sum += output[static_cast<std::size_t>(query) * width +
                         static_cast<std::size_t>(d)] *
                 d_output[static_cast<std::size_t>(query) * width +
                          static_cast<std::size_t>(d)];
    }
    result.d_row_sum[static_cast<std::size_t>(query)] = row_sum;
  }

  for (int query = 0; query < n_q; ++query) {
    for (int key = 0; key < n_kv; ++key) {
      if (!options.mask.allowed(query, key)) {
        continue;
      }

      double score = 0.0;
      for (int d = 0; d < head_dim; ++d) {
        score += q[static_cast<std::size_t>(query) * width +
                   static_cast<std::size_t>(d)] *
                 k[static_cast<std::size_t>(key) * width +
                   static_cast<std::size_t>(d)];
      }
      score *= scale;

      const double probability =
          std::exp(score - logsumexp[static_cast<std::size_t>(query)]);
      double d_probability = 0.0;
      for (int d = 0; d < head_dim; ++d) {
        d_probability +=
            d_output[static_cast<std::size_t>(query) * width +
                     static_cast<std::size_t>(d)] *
            v[static_cast<std::size_t>(key) * width +
              static_cast<std::size_t>(d)];
      }

      const double d_score =
          probability *
          (d_probability -
           result.d_row_sum[static_cast<std::size_t>(query)]);
      const double scaled_d_score = d_score * scale;

      for (int d = 0; d < head_dim; ++d) {
        const std::size_t d_index = static_cast<std::size_t>(d);
        result.dq[static_cast<std::size_t>(query) * width + d_index] +=
            scaled_d_score *
            k[static_cast<std::size_t>(key) * width + d_index];
        result.dk[static_cast<std::size_t>(key) * width + d_index] +=
            scaled_d_score *
            q[static_cast<std::size_t>(query) * width + d_index];
        result.dv[static_cast<std::size_t>(key) * width + d_index] +=
            probability *
            d_output[static_cast<std::size_t>(query) * width + d_index];
      }
    }
  }

  return result;
}

std::size_t count_brute_skipped_blocks(const Shape& shape,
                                       const TileConfig& tiles,
                                       const MaskConfig& mask) {
  std::size_t skipped = 0;
  for (int q_begin = 0; q_begin < shape.n_q; q_begin += tiles.block_q) {
    const int q_end = std::min(shape.n_q, q_begin + tiles.block_q);
    for (int k_begin = 0; k_begin < shape.n_kv;
         k_begin += tiles.block_kv) {
      const int k_end = std::min(shape.n_kv, k_begin + tiles.block_kv);
      bool has_allowed = false;
      for (int q = q_begin; q < q_end && !has_allowed; ++q) {
        for (int k = k_begin; k < k_end; ++k) {
          if (mask.allowed(q, k)) {
            has_allowed = true;
            break;
          }
        }
      }
      if (!has_allowed) {
        ++skipped;
      }
    }
  }
  return skipped;
}

void test_tiled_reference_matrix(int& failures) {
  const std::vector<Shape> shapes = {
      {1, 1, 1},   {1, 8, 3},   {2, 3, 1},   {4, 6, 3},
      {5, 7, 4},   {5, 9, 4},   {7, 7, 8},   {9, 13, 4},
      {13, 17, 8}, {17, 11, 16}, {3, 7, 2},
  };
  const std::vector<MaskConfig> masks = {
      MaskConfig::none(),
      MaskConfig::causal(),
      MaskConfig::causal(2),
      MaskConfig::sliding_window(2),
      MaskConfig::causal_sliding_window(3),
  };
  const std::vector<TileConfig> tiles = {
      {1, 1}, {2, 3}, {3, 2}, {4, 4}, {7, 5}, {64, 64},
  };

  std::mt19937_64 rng(20261206ULL);
  int combinations = 0;
  double worst_output = 0.0;
  double worst_lse = 0.0;
  double worst_dq = 0.0;
  double worst_dk = 0.0;
  double worst_dv = 0.0;
  double worst_d_row = 0.0;

  for (const Shape& shape : shapes) {
    const std::size_t q_count =
        static_cast<std::size_t>(shape.n_q) * shape.head_dim;
    const std::size_t kv_count =
        static_cast<std::size_t>(shape.n_kv) * shape.head_dim;
    std::vector<double> q = random_doubles(q_count, rng, 0.35);
    std::vector<double> k = random_doubles(kv_count, rng, 0.35);
    std::vector<double> v = random_doubles(kv_count, rng, 0.35);
    std::vector<double> d_output = random_doubles(q_count, rng, 0.45);

    for (const MaskConfig& mask : masks) {
      for (const TileConfig& tile : tiles) {
        AttentionOptions options;
        options.mask = mask;
        options.tiles = tile;

        const NaiveForwardResult expected_forward =
            naive_forward(q, k, v, shape.n_q, shape.n_kv, shape.head_dim,
                          options);
        const flash_attention::ForwardResult<double> actual_forward =
            flash_attention::forward(q.data(), k.data(), v.data(),
                                      shape.n_q, shape.n_kv,
                                      shape.head_dim, options);

        const NaiveBackwardResult expected_backward = naive_backward(
            q, k, v, expected_forward.output, expected_forward.logsumexp,
            d_output, shape.n_q, shape.n_kv, shape.head_dim, options);
        const flash_attention::BackwardResult<double> actual_backward =
            flash_attention::backward(
                q.data(), k.data(), v.data(), actual_forward.output.data(),
                actual_forward.logsumexp.data(), d_output.data(),
                shape.n_q, shape.n_kv, shape.head_dim, options);

        const std::string label_prefix =
            "matrix shape=" + std::to_string(shape.n_q) + "x" +
            std::to_string(shape.n_kv) + "xD" +
            std::to_string(shape.head_dim) + " tiles=" +
            std::to_string(tile.block_q) + "x" +
            std::to_string(tile.block_kv);

        worst_output = std::max(
            worst_output,
            check_vector(label_prefix + " O", actual_forward.output,
                         expected_forward.output, kAnalyticTolerance,
                         failures));
        worst_lse = std::max(
            worst_lse,
            check_vector(label_prefix + " L", actual_forward.logsumexp,
                         expected_forward.logsumexp, kAnalyticTolerance,
                         failures));
        worst_dq = std::max(
            worst_dq,
            check_vector(label_prefix + " dQ", actual_backward.dq,
                         expected_backward.dq, kAnalyticTolerance,
                         failures));
        worst_dk = std::max(
            worst_dk,
            check_vector(label_prefix + " dK", actual_backward.dk,
                         expected_backward.dk, kAnalyticTolerance,
                         failures));
        worst_dv = std::max(
            worst_dv,
            check_vector(label_prefix + " dV", actual_backward.dv,
                         expected_backward.dv, kAnalyticTolerance,
                         failures));
        worst_d_row = std::max(
            worst_d_row,
            check_vector(label_prefix + " D", actual_backward.d_row_sum,
                         expected_backward.d_row_sum, kAnalyticTolerance,
                         failures));

        const std::size_t expected_skipped =
            count_brute_skipped_blocks(shape, tile, mask);
        if (actual_forward.stats.skipped_pair_count != expected_skipped ||
            actual_backward.stats.skipped_pair_count != expected_skipped) {
          std::cerr << "FAIL skip count " << label_prefix
                    << " forward=" << actual_forward.stats.skipped_pair_count
                    << " backward="
                    << actual_backward.stats.skipped_pair_count
                    << " expected=" << expected_skipped << '\n';
          ++failures;
        }
        ++combinations;
      }
    }
  }

  std::cout << "[matrix] combinations=" << combinations
            << " worst |O|=" << std::scientific << std::setprecision(6)
            << worst_output << " |L|=" << worst_lse
            << " |dQ|=" << worst_dq << " |dK|=" << worst_dk
            << " |dV|=" << worst_dv << " |D|=" << worst_d_row
            << std::defaultfloat << '\n';

  if (worst_output >= kRequiredTolerance ||
      worst_lse >= kRequiredTolerance || worst_dq >= kRequiredTolerance ||
      worst_dk >= kRequiredTolerance || worst_dv >= kRequiredTolerance ||
      worst_d_row >= kRequiredTolerance) {
    std::cerr << "FAIL matrix worst error exceeds required tolerance\n";
    ++failures;
  }
}

void test_causal_block_skip_stats(int& failures) {
  constexpr int n_q = 7;
  constexpr int n_kv = 7;
  constexpr int head_dim = 2;
  std::mt19937_64 rng(77);
  std::vector<double> q =
      random_doubles(static_cast<std::size_t>(n_q) * head_dim, rng, 0.2);
  std::vector<double> k =
      random_doubles(static_cast<std::size_t>(n_kv) * head_dim, rng, 0.2);
  std::vector<double> v =
      random_doubles(static_cast<std::size_t>(n_kv) * head_dim, rng, 0.2);
  std::vector<double> d_output =
      random_doubles(static_cast<std::size_t>(n_q) * head_dim, rng, 0.2);

  AttentionOptions options;
  options.mask = MaskConfig::causal();
  options.tiles = TileConfig{3, 2};

  const flash_attention::ForwardResult<double> forward_result =
      flash_attention::forward(q.data(), k.data(), v.data(), n_q, n_kv,
                               head_dim, options);
  const flash_attention::BackwardResult<double> backward_result =
      flash_attention::backward(q.data(), k.data(), v.data(),
                                forward_result.output.data(),
                                forward_result.logsumexp.data(),
                                d_output.data(), n_q, n_kv, head_dim,
                                options);

  const TileStats& forward_stats = forward_result.stats;
  const TileStats& backward_stats = backward_result.stats;
  if (forward_stats.q_block_count != 3 ||
      forward_stats.kv_block_count != 4 ||
      forward_stats.pair_count != 12 ||
      forward_stats.skipped_pair_count != 3) {
    std::cerr << "FAIL forward causal skip stats: q="
              << forward_stats.q_block_count << " kv="
              << forward_stats.kv_block_count << " pairs="
              << forward_stats.pair_count << " skipped="
              << forward_stats.skipped_pair_count << '\n';
    ++failures;
  }
  if (backward_stats.q_block_count != 3 ||
      backward_stats.kv_block_count != 4 ||
      backward_stats.pair_count != 12 ||
      backward_stats.skipped_pair_count != 3) {
    std::cerr << "FAIL backward causal skip stats: q="
              << backward_stats.q_block_count << " kv="
              << backward_stats.kv_block_count << " pairs="
              << backward_stats.pair_count << " skipped="
              << backward_stats.skipped_pair_count << '\n';
    ++failures;
  }

  AttentionOptions window_options;
  window_options.mask = MaskConfig::causal_sliding_window(2);
  window_options.tiles = TileConfig{3, 3};
  const flash_attention::ForwardResult<double> window_result =
      flash_attention::forward(q.data(), k.data(), v.data(), n_q, n_kv,
                               head_dim, window_options);
  const std::size_t expected_window_skipped =
      count_brute_skipped_blocks({n_q, n_kv, head_dim},
                                 window_options.tiles,
                                 window_options.mask);
  if (window_result.stats.skipped_pair_count < 1 ||
      window_result.stats.skipped_pair_count != expected_window_skipped) {
    std::cerr << "FAIL sliding-window skip stats="
              << window_result.stats.skipped_pair_count
              << " expected=" << expected_window_skipped << '\n';
    ++failures;
  }
  std::cout << "[skip] causal skipped 3/12 blocks; sliding skipped "
            << window_result.stats.skipped_pair_count << '/'
            << window_result.stats.pair_count << '\n';
}

void test_finite_difference_gradients(int& failures) {
  constexpr Shape shape{4, 6, 3};
  std::mt19937_64 rng(13579);
  const std::vector<MaskConfig> masks = {
      MaskConfig::none(),
      MaskConfig::causal(),
      MaskConfig::sliding_window(2),
      MaskConfig::causal_sliding_window(2),
  };

  for (const MaskConfig& mask : masks) {
    std::vector<double> q =
        random_doubles(static_cast<std::size_t>(shape.n_q) * shape.head_dim,
                       rng, 0.18);
    std::vector<double> k =
        random_doubles(static_cast<std::size_t>(shape.n_kv) * shape.head_dim,
                       rng, 0.18);
    std::vector<double> v =
        random_doubles(static_cast<std::size_t>(shape.n_kv) * shape.head_dim,
                       rng, 0.18);
    std::vector<double> d_output =
        random_doubles(static_cast<std::size_t>(shape.n_q) * shape.head_dim,
                       rng, 0.25);

    AttentionOptions options;
    options.mask = mask;
    options.tiles = TileConfig{2, 2};

    const flash_attention::ForwardResult<double> forward_result =
        flash_attention::forward(q.data(), k.data(), v.data(), shape.n_q,
                                 shape.n_kv, shape.head_dim, options);
    const flash_attention::BackwardResult<double> analytic =
        flash_attention::backward(q.data(), k.data(), v.data(),
                                  forward_result.output.data(),
                                  forward_result.logsumexp.data(),
                                  d_output.data(), shape.n_q, shape.n_kv,
                                  shape.head_dim, options);

    auto scalar_loss = [&](const std::vector<double>& q_value,
                           const std::vector<double>& k_value,
                           const std::vector<double>& v_value) {
      const flash_attention::ForwardResult<double> perturbed =
          flash_attention::forward(q_value.data(), k_value.data(),
                                   v_value.data(), shape.n_q, shape.n_kv,
                                   shape.head_dim, options);
      double loss = 0.0;
      for (std::size_t i = 0; i < perturbed.output.size(); ++i) {
        loss += perturbed.output[i] * d_output[i];
      }
      return loss;
    };

    constexpr double epsilon = 1e-5;
    double worst_gradient_error = 0.0;

    for (std::size_t i = 0; i < q.size(); ++i) {
      const double original = q[i];
      q[i] = original + epsilon;
      const double loss_plus = scalar_loss(q, k, v);
      q[i] = original - epsilon;
      const double loss_minus = scalar_loss(q, k, v);
      q[i] = original;
      const double numerical = (loss_plus - loss_minus) / (2.0 * epsilon);
      worst_gradient_error = std::max(
          worst_gradient_error,
          std::fabs(numerical - analytic.dq[i]));
    }
    for (std::size_t i = 0; i < k.size(); ++i) {
      const double original = k[i];
      k[i] = original + epsilon;
      const double loss_plus = scalar_loss(q, k, v);
      k[i] = original - epsilon;
      const double loss_minus = scalar_loss(q, k, v);
      k[i] = original;
      const double numerical = (loss_plus - loss_minus) / (2.0 * epsilon);
      worst_gradient_error = std::max(
          worst_gradient_error,
          std::fabs(numerical - analytic.dk[i]));
    }
    for (std::size_t i = 0; i < v.size(); ++i) {
      const double original = v[i];
      v[i] = original + epsilon;
      const double loss_plus = scalar_loss(q, k, v);
      v[i] = original - epsilon;
      const double loss_minus = scalar_loss(q, k, v);
      v[i] = original;
      const double numerical = (loss_plus - loss_minus) / (2.0 * epsilon);
      worst_gradient_error = std::max(
          worst_gradient_error,
          std::fabs(numerical - analytic.dv[i]));
    }

    std::cout << "[finite-diff] mask variant worst gradient error="
              << std::scientific << std::setprecision(6)
              << worst_gradient_error << std::defaultfloat << '\n';
    if (worst_gradient_error > kRequiredTolerance) {
      std::cerr << "FAIL finite differences for mask variant\n";
      ++failures;
    }
  }
}

void test_extreme_logits(int& failures) {
  constexpr int n_q = 4;
  constexpr int n_kv = 6;
  constexpr int head_dim = 1;
  const std::vector<double> q = {1e4, -1e4, 0.0, 1e4};
  const std::vector<double> k = {1e2, -1e2, 1e2, -1e2, 0.0, 1e2};
  const std::vector<double> v = {1.0, -1.0, 2.0, -2.0, 3.0, -3.0};
  const std::vector<double> d_output = {0.7, -0.4, 0.2, -0.9};

  AttentionOptions options;
  options.softmax_scale = 1.0;
  options.mask = MaskConfig::causal();
  options.tiles = TileConfig{2, 2};

  const flash_attention::ForwardResult<double> forward_result =
      flash_attention::forward(q.data(), k.data(), v.data(), n_q, n_kv,
                               head_dim, options);
  if (!all_finite(forward_result.output) ||
      !all_finite(forward_result.logsumexp)) {
    std::cerr << "FAIL extreme logits forward produced NaN/Inf\n";
    ++failures;
  }

  const NaiveForwardResult expected_forward =
      naive_forward(q, k, v, n_q, n_kv, head_dim, options);
  check_vector("extreme forward O", forward_result.output,
               expected_forward.output, kRequiredTolerance, failures);
  check_vector("extreme forward L", forward_result.logsumexp,
               expected_forward.logsumexp, kRequiredTolerance, failures);

  const flash_attention::BackwardResult<double> backward_result =
      flash_attention::backward(q.data(), k.data(), v.data(),
                                forward_result.output.data(),
                                forward_result.logsumexp.data(),
                                d_output.data(), n_q, n_kv, head_dim,
                                options);
  if (!all_finite(backward_result.dq) || !all_finite(backward_result.dk) ||
      !all_finite(backward_result.dv) ||
      !all_finite(backward_result.d_row_sum)) {
    std::cerr << "FAIL extreme logits backward produced NaN/Inf\n";
    ++failures;
  }

  const NaiveBackwardResult expected_backward = naive_backward(
      q, k, v, expected_forward.output, expected_forward.logsumexp,
      d_output, n_q, n_kv, head_dim, options);
  check_vector("extreme dQ", backward_result.dq, expected_backward.dq,
               kRequiredTolerance, failures);
  check_vector("extreme dK", backward_result.dk, expected_backward.dk,
               kRequiredTolerance, failures);
  check_vector("extreme dV", backward_result.dv, expected_backward.dv,
               kRequiredTolerance, failures);

  const std::vector<double> huge_q = {1e200, -1e200, 1e200};
  const std::vector<double> huge_k = {1e100, -1e100, 1e100};
  const std::vector<double> huge_v = {1.0, -1.0, 2.0};
  const std::vector<double> huge_d_output = {0.3, -0.7, 0.5};
  AttentionOptions huge_options;
  huge_options.softmax_scale = 1.0;
  huge_options.mask = MaskConfig::causal();
  huge_options.tiles = TileConfig{1, 1};

  const flash_attention::ForwardResult<double> huge_forward =
      flash_attention::forward(huge_q.data(), huge_k.data(), huge_v.data(),
                               3, 3, 1, huge_options);
  const flash_attention::BackwardResult<double> huge_backward =
      flash_attention::backward(huge_q.data(), huge_k.data(), huge_v.data(),
                                huge_forward.output.data(),
                                huge_forward.logsumexp.data(),
                                huge_d_output.data(), 3, 3, 1,
                                huge_options);
  if (!all_finite(huge_forward.output) ||
      !all_finite(huge_forward.logsumexp) ||
      !all_finite(huge_backward.dq) || !all_finite(huge_backward.dk) ||
      !all_finite(huge_backward.dv)) {
    std::cerr << "FAIL 1e300-scale logits produced NaN/Inf\n";
    ++failures;
  }
  std::cout << "[extreme] large logit and 1e300-scale stability checks passed\n";
}

void test_float_scalar_path(int& failures) {
  constexpr int n_q = 3;
  constexpr int n_kv = 5;
  constexpr int head_dim = 4;
  std::mt19937 rng(24680);
  std::uniform_real_distribution<float> distribution(-0.25f, 0.25f);
  std::vector<float> q(static_cast<std::size_t>(n_q) * head_dim);
  std::vector<float> k(static_cast<std::size_t>(n_kv) * head_dim);
  std::vector<float> v(static_cast<std::size_t>(n_kv) * head_dim);
  std::vector<float> d_output(static_cast<std::size_t>(n_q) * head_dim);
  for (float& value : q) {
    value = distribution(rng);
  }
  for (float& value : k) {
    value = distribution(rng);
  }
  for (float& value : v) {
    value = distribution(rng);
  }
  for (float& value : d_output) {
    value = distribution(rng);
  }

  AttentionOptions options;
  options.mask = MaskConfig::causal_sliding_window(2);
  options.tiles = TileConfig{2, 2};

  const flash_attention::ForwardResult<float> forward_result =
      flash_attention::forward<float>(q.data(), k.data(), v.data(), n_q,
                                       n_kv, head_dim, options);
  const flash_attention::BackwardResult<float> backward_result =
      flash_attention::backward<float>(
          q.data(), k.data(), v.data(), forward_result.output.data(),
          forward_result.logsumexp.data(), d_output.data(), n_q, n_kv,
          head_dim, options);

  if (!all_finite(forward_result.output) ||
      !all_finite(forward_result.logsumexp) ||
      !all_finite(backward_result.dq) || !all_finite(backward_result.dk) ||
      !all_finite(backward_result.dv)) {
    std::cerr << "FAIL float path produced NaN/Inf\n";
    ++failures;
  }

  const std::vector<double> qd(q.begin(), q.end());
  const std::vector<double> kd(k.begin(), k.end());
  const std::vector<double> vd(v.begin(), v.end());
  const std::vector<double> dd(d_output.begin(), d_output.end());
  const NaiveForwardResult expected_forward =
      naive_forward(qd, kd, vd, n_q, n_kv, head_dim, options);
  const NaiveBackwardResult expected_backward = naive_backward(
      qd, kd, vd, expected_forward.output, expected_forward.logsumexp, dd,
      n_q, n_kv, head_dim, options);

  std::vector<double> actual_output(forward_result.output.begin(),
                                    forward_result.output.end());
  std::vector<double> actual_lse(forward_result.logsumexp.begin(),
                                 forward_result.logsumexp.end());
  std::vector<double> actual_dq(backward_result.dq.begin(),
                                backward_result.dq.end());
  std::vector<double> actual_dk(backward_result.dk.begin(),
                                backward_result.dk.end());
  std::vector<double> actual_dv(backward_result.dv.begin(),
                                backward_result.dv.end());

  check_vector("float O", actual_output, expected_forward.output,
               kRequiredTolerance, failures);
  check_vector("float L", actual_lse, expected_forward.logsumexp,
               kRequiredTolerance, failures);
  check_vector("float dQ", actual_dq, expected_backward.dq,
               kRequiredTolerance, failures);
  check_vector("float dK", actual_dk, expected_backward.dk,
               kRequiredTolerance, failures);
  check_vector("float dV", actual_dv, expected_backward.dv,
               kRequiredTolerance, failures);
  std::cout << "[float] float scalar path compared against double oracle\n";
}

void test_vector_api_and_validation(int& failures) {
  const std::vector<double> q = {0.1, -0.2, 0.3, 0.4};
  const std::vector<double> k = {0.2, -0.1, 0.5, -0.3, 0.0};
  const std::vector<double> v = {1.0, 2.0, 3.0, 4.0, 5.0};
  const std::vector<double> d_output = {0.2, -0.3, 0.1, 0.4};

  AttentionOptions options;
  options.mask = MaskConfig::causal_sliding_window(2);
  options.tiles = TileConfig{2, 2};

  const flash_attention::ForwardResult<double> vector_forward =
      flash_attention::forward(q, k, v, 1, options);
  const flash_attention::ForwardResult<double> pointer_forward =
      flash_attention::forward(q.data(), k.data(), v.data(), 4, 5, 1,
                               options);
  check_vector("vector forward O", vector_forward.output,
               pointer_forward.output, 1e-15, failures);
  check_vector("vector forward L", vector_forward.logsumexp,
               pointer_forward.logsumexp, 1e-15, failures);

  const flash_attention::BackwardResult<double> vector_backward =
      flash_attention::backward(q, k, v, d_output, 1, vector_forward,
                                options);
  const flash_attention::BackwardResult<double> pointer_backward =
      flash_attention::backward(q.data(), k.data(), v.data(),
                                vector_forward.output.data(),
                                vector_forward.logsumexp.data(),
                                d_output.data(), 4, 5, 1, options);
  check_vector("vector backward dQ", vector_backward.dq,
               pointer_backward.dq, 1e-15, failures);
  check_vector("vector backward dK", vector_backward.dk,
               pointer_backward.dk, 1e-15, failures);
  check_vector("vector backward dV", vector_backward.dv,
               pointer_backward.dv, 1e-15, failures);

  bool caught_bad_dimension = false;
  try {
    (void)flash_attention::forward(q, k, v, 2, options);
  } catch (const std::invalid_argument&) {
    caught_bad_dimension = true;
  }
  if (!caught_bad_dimension) {
    std::cerr << "FAIL expected divisibility validation\n";
    ++failures;
  }

  AttentionOptions bad_tiles = options;
  bad_tiles.tiles.block_q = 0;
  bool caught_bad_tile = false;
  try {
    (void)flash_attention::forward(q, k, v, 1, bad_tiles);
  } catch (const std::invalid_argument&) {
    caught_bad_tile = true;
  }
  if (!caught_bad_tile) {
    std::cerr << "FAIL expected tile validation\n";
    ++failures;
  }

  bool caught_null_pointer = false;
  try {
    (void)flash_attention::forward(static_cast<const double*>(nullptr),
                                    k.data(), v.data(), 4, 5, 1, options);
  } catch (const std::invalid_argument&) {
    caught_null_pointer = true;
  }
  if (!caught_null_pointer) {
    std::cerr << "FAIL expected null pointer validation\n";
    ++failures;
  }

  const std::vector<double> wrong_d_output = {1.0, 2.0, 3.0};
  bool caught_shape_mismatch = false;
  try {
    (void)flash_attention::backward(q, k, v, wrong_d_output, 1,
                                     vector_forward, options);
  } catch (const std::invalid_argument&) {
    caught_shape_mismatch = true;
  }
  if (!caught_shape_mismatch) {
    std::cerr << "FAIL expected backward shape validation\n";
    ++failures;
  }

  std::cout << "[api] vector/pointer APIs and argument validation passed\n";
}

}  // namespace

int main() {
  std::cout << "FlashAttention-2 tiled forward/backward test suite\n";
  int failures = 0;
  test_tiled_reference_matrix(failures);
  test_causal_block_skip_stats(failures);
  test_finite_difference_gradients(failures);
  test_extreme_logits(failures);
  test_float_scalar_path(failures);
  test_vector_api_and_validation(failures);

  if (failures != 0) {
    std::cerr << "\nFlashAttention-2 tests failed with " << failures
              << " check group(s).\n";
    return 1;
  }
  std::cout << "\nAll FlashAttention-2 tests passed; required absolute "
               "tolerance is "
            << kRequiredTolerance << ".\n";
  return 0;
}
