#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace flash_attention {

struct MaskConfig {
  bool causal_enabled = false;
  std::int64_t causal_offset = 0;
  std::int64_t window_left = -1;
  std::int64_t window_right = -1;

  static MaskConfig none() noexcept {
    return MaskConfig{};
  }

  static MaskConfig causal(std::int64_t offset = 0) noexcept {
    MaskConfig config;
    config.causal_enabled = true;
    config.causal_offset = offset;
    return config;
  }

  static MaskConfig sliding_window(std::int64_t radius) noexcept {
    MaskConfig config;
    config.window_left = radius;
    config.window_right = radius;
    return config;
  }

  static MaskConfig causal_sliding_window(std::int64_t distance) noexcept {
    MaskConfig config = causal();
    config.window_left = distance;
    config.window_right = 0;
    return config;
  }

  bool allowed(int query, int key) const noexcept {
    const std::int64_t q = static_cast<std::int64_t>(query);
    const std::int64_t k = static_cast<std::int64_t>(key);
    if (causal_enabled && k > q + causal_offset) {
      return false;
    }
    if (window_left >= 0 && k < q - window_left) {
      return false;
    }
    if (window_right >= 0 && k > q + window_right) {
      return false;
    }
    return true;
  }
};

struct TileConfig {
  int block_q = 64;
  int block_kv = 64;
};

struct AttentionOptions {
  double softmax_scale = 0.0;
  MaskConfig mask{};
  TileConfig tiles{};
};

struct TileStats {
  std::size_t q_block_count = 0;
  std::size_t kv_block_count = 0;
  std::size_t pair_count = 0;
  std::size_t skipped_pair_count = 0;
};

template <class T>
struct ForwardResult {
  std::vector<T> output;
  std::vector<T> logsumexp;
  TileStats stats;
};

template <class T>
struct BackwardResult {
  std::vector<T> dq;
  std::vector<T> dk;
  std::vector<T> dv;
  std::vector<T> d_row_sum;
  TileStats stats;
};

namespace detail {

template <class T>
struct Accumulator {
  using type = T;
};

template <>
struct Accumulator<float> {
  using type = double;
};

inline void validate_options(int n_q, int n_kv, int head_dim,
                             const AttentionOptions& options) {
  if (n_q <= 0 || n_kv <= 0 || head_dim <= 0) {
    throw std::invalid_argument(
        "flash_attention: n_q, n_kv and head_dim must be positive");
  }
  if (options.tiles.block_q <= 0 || options.tiles.block_kv <= 0) {
    throw std::invalid_argument(
        "flash_attention: tile sizes must be positive");
  }
  if (!std::isfinite(options.softmax_scale) ||
      options.softmax_scale < 0.0) {
    throw std::invalid_argument(
        "flash_attention: softmax_scale must be finite and non-negative");
  }
  if (options.mask.window_left < -1 || options.mask.window_right < -1) {
    throw std::invalid_argument(
        "flash_attention: window bounds must be -1 (disabled) or non-negative");
  }
}

inline bool tile_fully_masked(int q_begin, int q_end, int k_begin,
                              int k_end, const MaskConfig& mask) noexcept {
  const std::int64_t q_min = static_cast<std::int64_t>(q_begin);
  const std::int64_t q_max = static_cast<std::int64_t>(q_end - 1);
  const std::int64_t k_min = static_cast<std::int64_t>(k_begin);
  const std::int64_t k_max = static_cast<std::int64_t>(k_end - 1);

  if (mask.causal_enabled && k_min > q_max + mask.causal_offset) {
    return true;
  }
  if (mask.window_right >= 0 && k_min > q_max + mask.window_right) {
    return true;
  }
  if (mask.window_left >= 0 && k_max < q_min - mask.window_left) {
    return true;
  }
  return false;
}

}  // namespace detail

template <class T>
void forward_into(const T* q, const T* k, const T* v, T* output,
                   T* logsumexp, int n_q, int n_kv, int head_dim,
                   const AttentionOptions& options = AttentionOptions{},
                   TileStats* stats = nullptr) {
  static_assert(std::is_floating_point<T>::value,
                "flash_attention requires a floating-point scalar type");
  detail::validate_options(n_q, n_kv, head_dim, options);
  if (q == nullptr || k == nullptr || v == nullptr || output == nullptr ||
      logsumexp == nullptr) {
    throw std::invalid_argument("flash_attention: a required pointer is null");
  }

  using Acc = typename detail::Accumulator<T>::type;
  const Acc scale = options.softmax_scale == 0.0
                         ? Acc{1} / std::sqrt(static_cast<Acc>(head_dim))
                         : static_cast<Acc>(options.softmax_scale);
  const int block_q = options.tiles.block_q;
  const int block_kv = options.tiles.block_kv;
  const int q_block_count = (n_q + block_q - 1) / block_q;
  const int kv_block_count = (n_kv + block_kv - 1) / block_kv;
  const Acc negative_infinity = -std::numeric_limits<Acc>::infinity();
  const std::size_t dimension = static_cast<std::size_t>(head_dim);
  const std::size_t tile_stride = static_cast<std::size_t>(block_kv);

  if (stats != nullptr) {
    stats->q_block_count = static_cast<std::size_t>(q_block_count);
    stats->kv_block_count = static_cast<std::size_t>(kv_block_count);
    stats->pair_count = 0;
    stats->skipped_pair_count = 0;
  }

  std::vector<Acc> max_logit(static_cast<std::size_t>(block_q),
                             negative_infinity);
  std::vector<Acc> denominator(static_cast<std::size_t>(block_q), Acc{0});
  std::vector<Acc> output_accumulator(
      static_cast<std::size_t>(block_q) * dimension, Acc{0});
  std::vector<Acc> tile(
      static_cast<std::size_t>(block_q) * tile_stride, Acc{0});
  std::vector<Acc> tile_max(static_cast<std::size_t>(block_q),
                            negative_infinity);
  std::vector<unsigned char> allowed(tile.size(), 0);

  for (int q_begin = 0; q_begin < n_q; q_begin += block_q) {
    const int q_end = std::min(n_q, q_begin + block_q);
    const int q_width = q_end - q_begin;

    for (int qi = 0; qi < q_width; ++qi) {
      max_logit[static_cast<std::size_t>(qi)] = negative_infinity;
      denominator[static_cast<std::size_t>(qi)] = Acc{0};
      tile_max[static_cast<std::size_t>(qi)] = negative_infinity;
    }
    std::fill(output_accumulator.begin(),
              output_accumulator.begin() +
                  static_cast<std::ptrdiff_t>(q_width * head_dim),
              Acc{0});

    for (int k_begin = 0; k_begin < n_kv; k_begin += block_kv) {
      const int k_end = std::min(n_kv, k_begin + block_kv);
      const int k_width = k_end - k_begin;

      if (stats != nullptr) {
        ++stats->pair_count;
      }
      if (detail::tile_fully_masked(q_begin, q_end, k_begin, k_end,
                                    options.mask)) {
        if (stats != nullptr) {
          ++stats->skipped_pair_count;
        }
        continue;
      }

      for (int qi = 0; qi < q_width; ++qi) {
        const int query = q_begin + qi;
        const std::size_t q_offset =
            static_cast<std::size_t>(query) * dimension;
        const T* q_row = q + q_offset;
        Acc row_max = negative_infinity;

        for (int kj = 0; kj < k_width; ++kj) {
          const int key = k_begin + kj;
          const std::size_t index =
              static_cast<std::size_t>(qi) * tile_stride +
              static_cast<std::size_t>(kj);

          if (!options.mask.allowed(query, key)) {
            allowed[index] = 0;
            tile[index] = negative_infinity;
            continue;
          }

          allowed[index] = 1;
          const T* k_row = k + static_cast<std::size_t>(key) * dimension;
          Acc dot_product = Acc{0};
          for (int d = 0; d < head_dim; ++d) {
            dot_product += static_cast<Acc>(q_row[d]) *
                           static_cast<Acc>(k_row[d]);
          }

          const Acc score = dot_product * scale;
          tile[index] = score;
          if (score > row_max) {
            row_max = score;
          }
        }
        tile_max[static_cast<std::size_t>(qi)] = row_max;
      }

      for (int qi = 0; qi < q_width; ++qi) {
        const std::size_t row_index = static_cast<std::size_t>(qi);
        const std::size_t tile_row_offset = row_index * tile_stride;
        const Acc old_max = max_logit[row_index];
        const Acc new_max = std::max(old_max, tile_max[row_index]);
        const Acc rescale =
            std::isfinite(old_max) ? std::exp(old_max - new_max) : Acc{0};

        Acc row_sum = Acc{0};
        for (int kj = 0; kj < k_width; ++kj) {
          const std::size_t index = tile_row_offset +
                                    static_cast<std::size_t>(kj);
          if (allowed[index] != 0) {
            const Acc probability = std::exp(tile[index] - new_max);
            tile[index] = probability;
            row_sum += probability;
          } else {
            tile[index] = Acc{0};
          }
        }

        denominator[row_index] =
            denominator[row_index] * rescale + row_sum;
        max_logit[row_index] = new_max;

        Acc* output_row =
            output_accumulator.data() + row_index * dimension;
        for (int d = 0; d < head_dim; ++d) {
          output_row[d] *= rescale;
        }

        for (int kj = 0; kj < k_width; ++kj) {
          const Acc probability =
              tile[tile_row_offset + static_cast<std::size_t>(kj)];
          if (probability == Acc{0}) {
            continue;
          }
          const T* v_row =
              v + static_cast<std::size_t>(k_begin + kj) * dimension;
          for (int d = 0; d < head_dim; ++d) {
            output_row[d] +=
                probability * static_cast<Acc>(v_row[d]);
          }
        }
      }
    }

    for (int qi = 0; qi < q_width; ++qi) {
      const int query = q_begin + qi;
      const std::size_t output_offset =
          static_cast<std::size_t>(query) * dimension;
      const Acc row_denominator = denominator[static_cast<std::size_t>(qi)];

      if (row_denominator > Acc{0}) {
        const Acc inverse_denominator = Acc{1} / row_denominator;
        const Acc logsumexp_value =
            max_logit[static_cast<std::size_t>(qi)] +
            std::log(row_denominator);
        const Acc* output_row =
            output_accumulator.data() +
            static_cast<std::size_t>(qi) * dimension;

        for (int d = 0; d < head_dim; ++d) {
          output[output_offset + static_cast<std::size_t>(d)] =
              static_cast<T>(output_row[d] * inverse_denominator);
        }
        logsumexp[query] = static_cast<T>(logsumexp_value);
      } else {
        for (int d = 0; d < head_dim; ++d) {
          output[output_offset + static_cast<std::size_t>(d)] = T{0};
        }
        logsumexp[query] = static_cast<T>(negative_infinity);
      }
    }
  }
}

template <class T>
ForwardResult<T> forward(const T* q, const T* k, const T* v, int n_q,
                          int n_kv, int head_dim,
                          const AttentionOptions& options = AttentionOptions{}) {
  ForwardResult<T> result;
  result.output.resize(static_cast<std::size_t>(n_q) *
                       static_cast<std::size_t>(head_dim));
  result.logsumexp.resize(static_cast<std::size_t>(n_q));
  forward_into(q, k, v, result.output.data(), result.logsumexp.data(), n_q,
               n_kv, head_dim, options, &result.stats);
  return result;
}

template <class T>
ForwardResult<T> forward(const std::vector<T>& q, const std::vector<T>& k,
                         const std::vector<T>& v, int head_dim,
                         const AttentionOptions& options = AttentionOptions{}) {
  if (head_dim <= 0) {
    throw std::invalid_argument(
        "flash_attention: head_dim must be positive");
  }
  const std::size_t width = static_cast<std::size_t>(head_dim);
  if (q.size() % width != 0 || k.size() % width != 0 ||
      v.size() % width != 0) {
    throw std::invalid_argument(
        "flash_attention: Q, K and V sizes must be divisible by head_dim");
  }
  const int n_q = static_cast<int>(q.size() / width);
  const int n_kv = static_cast<int>(k.size() / width);
  return forward(q.data(), k.data(), v.data(), n_q, n_kv, head_dim, options);
}

template <class T>
void backward_into(const T* q, const T* k, const T* v, const T* output,
                   const T* logsumexp, const T* d_output, int n_q,
                   int n_kv, int head_dim,
                   const AttentionOptions& options, T* dq, T* dk, T* dv,
                   T* d_row_sum = nullptr, TileStats* stats = nullptr) {
  static_assert(std::is_floating_point<T>::value,
                "flash_attention requires a floating-point scalar type");
  detail::validate_options(n_q, n_kv, head_dim, options);
  if (q == nullptr || k == nullptr || v == nullptr || output == nullptr ||
      logsumexp == nullptr || d_output == nullptr || dq == nullptr ||
      dk == nullptr || dv == nullptr) {
    throw std::invalid_argument("flash_attention: a required pointer is null");
  }

  using Acc = typename detail::Accumulator<T>::type;
  const Acc scale = options.softmax_scale == 0.0
                         ? Acc{1} / std::sqrt(static_cast<Acc>(head_dim))
                         : static_cast<Acc>(options.softmax_scale);
  const int block_q = options.tiles.block_q;
  const int block_kv = options.tiles.block_kv;
  const int q_block_count = (n_q + block_q - 1) / block_q;
  const int kv_block_count = (n_kv + block_kv - 1) / block_kv;
  const Acc negative_infinity = -std::numeric_limits<Acc>::infinity();
  const std::size_t dimension = static_cast<std::size_t>(head_dim);

  if (stats != nullptr) {
    stats->q_block_count = static_cast<std::size_t>(q_block_count);
    stats->kv_block_count = static_cast<std::size_t>(kv_block_count);
    stats->pair_count = 0;
    stats->skipped_pair_count = 0;
  }

  std::vector<Acc> d_row(n_q, Acc{0});
  for (int query = 0; query < n_q; ++query) {
    const std::size_t offset = static_cast<std::size_t>(query) * dimension;
    Acc row_sum = Acc{0};
    for (int d = 0; d < head_dim; ++d) {
      row_sum += static_cast<Acc>(output[offset + static_cast<std::size_t>(d)]) *
                 static_cast<Acc>(d_output[offset + static_cast<std::size_t>(d)]);
    }
    d_row[static_cast<std::size_t>(query)] = row_sum;
  }

  std::vector<Acc> dq_accumulator(
      static_cast<std::size_t>(n_q) * dimension, Acc{0});
  std::vector<Acc> dk_accumulator(
      static_cast<std::size_t>(n_kv) * dimension, Acc{0});
  std::vector<Acc> dv_accumulator(
      static_cast<std::size_t>(n_kv) * dimension, Acc{0});

  for (int k_begin = 0; k_begin < n_kv; k_begin += block_kv) {
    const int k_end = std::min(n_kv, k_begin + block_kv);
    const int k_width = k_end - k_begin;
    const std::size_t k_tile_width = static_cast<std::size_t>(k_width);

    std::vector<Acc> dk_tile(k_tile_width * dimension, Acc{0});
    std::vector<Acc> dv_tile(k_tile_width * dimension, Acc{0});
    std::vector<Acc> work(static_cast<std::size_t>(block_q) * k_tile_width,
                          Acc{0});
    std::vector<unsigned char> allowed(work.size(), 0);

    for (int q_begin = 0; q_begin < n_q; q_begin += block_q) {
      const int q_end = std::min(n_q, q_begin + block_q);
      const int q_width = q_end - q_begin;

      if (stats != nullptr) {
        ++stats->pair_count;
      }
      if (detail::tile_fully_masked(q_begin, q_end, k_begin, k_end,
                                    options.mask)) {
        if (stats != nullptr) {
          ++stats->skipped_pair_count;
        }
        continue;
      }

      for (int qi = 0; qi < q_width; ++qi) {
        const int query = q_begin + qi;
        const T* q_row =
            q + static_cast<std::size_t>(query) * dimension;
        for (int kj = 0; kj < k_width; ++kj) {
          const int key = k_begin + kj;
          const std::size_t index =
              static_cast<std::size_t>(qi) * k_tile_width +
              static_cast<std::size_t>(kj);

          if (!options.mask.allowed(query, key)) {
            allowed[index] = 0;
            work[index] = negative_infinity;
            continue;
          }

          allowed[index] = 1;
          const T* k_row =
              k + static_cast<std::size_t>(key) * dimension;
          Acc dot_product = Acc{0};
          for (int d = 0; d < head_dim; ++d) {
            dot_product += static_cast<Acc>(q_row[d]) *
                           static_cast<Acc>(k_row[d]);
          }
          work[index] = dot_product * scale;
        }
      }

      for (int qi = 0; qi < q_width; ++qi) {
        const int query = q_begin + qi;
        const std::size_t row_offset =
            static_cast<std::size_t>(qi) * k_tile_width;
        const Acc lse_value =
            static_cast<Acc>(logsumexp[static_cast<std::size_t>(query)]);
        const bool lse_is_finite = std::isfinite(lse_value);

        for (int kj = 0; kj < k_width; ++kj) {
          const std::size_t index =
              row_offset + static_cast<std::size_t>(kj);
          if (allowed[index] == 0) {
            work[index] = Acc{0};
            continue;
          }
          work[index] = lse_is_finite
                             ? std::exp(work[index] - lse_value)
                             : Acc{0};
        }
      }

      for (int qi = 0; qi < q_width; ++qi) {
        const int query = q_begin + qi;
        const std::size_t q_offset =
            static_cast<std::size_t>(query) * dimension;
        const std::size_t row_offset =
            static_cast<std::size_t>(qi) * k_tile_width;
        const T* q_row = q + q_offset;
        const T* d_output_row = d_output + q_offset;
        const Acc row_d = d_row[static_cast<std::size_t>(query)];

        for (int kj = 0; kj < k_width; ++kj) {
          const std::size_t index =
              row_offset + static_cast<std::size_t>(kj);
          if (allowed[index] == 0) {
            continue;
          }

          const Acc probability = work[index];
          const int key = k_begin + kj;
          const std::size_t k_offset =
              static_cast<std::size_t>(key) * dimension;
          const std::size_t k_tile_offset =
              static_cast<std::size_t>(kj) * dimension;
          const T* k_row = k + k_offset;
          const T* v_row = v + k_offset;

          Acc d_probability = Acc{0};
          for (int d = 0; d < head_dim; ++d) {
            d_probability +=
                static_cast<Acc>(d_output_row[d]) *
                static_cast<Acc>(v_row[d]);
          }

          const Acc d_score =
              probability * (d_probability - row_d);
          const Acc scaled_d_score = d_score * scale;

          for (int d = 0; d < head_dim; ++d) {
            const std::size_t d_index = static_cast<std::size_t>(d);
            dq_accumulator[q_offset + d_index] +=
                scaled_d_score * static_cast<Acc>(k_row[d]);
            dk_tile[k_tile_offset + d_index] +=
                scaled_d_score * static_cast<Acc>(q_row[d]);
            dv_tile[k_tile_offset + d_index] +=
                probability * static_cast<Acc>(d_output_row[d]);
          }
        }
      }
    }

    for (int kj = 0; kj < k_width; ++kj) {
      const std::size_t global_k_offset =
          static_cast<std::size_t>(k_begin + kj) * dimension;
      const std::size_t tile_k_offset =
          static_cast<std::size_t>(kj) * dimension;
      for (int d = 0; d < head_dim; ++d) {
        const std::size_t d_index = static_cast<std::size_t>(d);
        dk_accumulator[global_k_offset + d_index] +=
            dk_tile[tile_k_offset + d_index];
        dv_accumulator[global_k_offset + d_index] +=
            dv_tile[tile_k_offset + d_index];
      }
    }
  }

  for (std::size_t i = 0; i < dq_accumulator.size(); ++i) {
    dq[i] = static_cast<T>(dq_accumulator[i]);
  }
  for (std::size_t i = 0; i < dk_accumulator.size(); ++i) {
    dk[i] = static_cast<T>(dk_accumulator[i]);
  }
  for (std::size_t i = 0; i < dv_accumulator.size(); ++i) {
    dv[i] = static_cast<T>(dv_accumulator[i]);
  }
  if (d_row_sum != nullptr) {
    for (int query = 0; query < n_q; ++query) {
      d_row_sum[query] =
          static_cast<T>(d_row[static_cast<std::size_t>(query)]);
    }
  }
}

template <class T>
BackwardResult<T> backward(const T* q, const T* k, const T* v,
                           const T* output, const T* logsumexp,
                           const T* d_output, int n_q, int n_kv,
                           int head_dim,
                           const AttentionOptions& options = AttentionOptions{}) {
  BackwardResult<T> result;
  result.dq.resize(static_cast<std::size_t>(n_q) *
                   static_cast<std::size_t>(head_dim));
  result.dk.resize(static_cast<std::size_t>(n_kv) *
                   static_cast<std::size_t>(head_dim));
  result.dv.resize(static_cast<std::size_t>(n_kv) *
                   static_cast<std::size_t>(head_dim));
  result.d_row_sum.resize(static_cast<std::size_t>(n_q));
  backward_into(q, k, v, output, logsumexp, d_output, n_q, n_kv, head_dim,
                options, result.dq.data(), result.dk.data(),
                result.dv.data(), result.d_row_sum.data(), &result.stats);
  return result;
}

template <class T>
BackwardResult<T> backward(const std::vector<T>& q, const std::vector<T>& k,
                           const std::vector<T>& v,
                           const std::vector<T>& d_output, int head_dim,
                           const ForwardResult<T>& forward_result,
                           const AttentionOptions& options = AttentionOptions{}) {
  if (head_dim <= 0) {
    throw std::invalid_argument(
        "flash_attention: head_dim must be positive");
  }
  const std::size_t width = static_cast<std::size_t>(head_dim);
  if (q.size() % width != 0 || k.size() % width != 0 ||
      v.size() % width != 0 || d_output.size() % width != 0) {
    throw std::invalid_argument(
        "flash_attention: tensor sizes must be divisible by head_dim");
  }
  const int n_q = static_cast<int>(q.size() / width);
  const int n_kv = static_cast<int>(k.size() / width);
  if (d_output.size() != q.size() ||
      forward_result.output.size() != q.size() ||
      forward_result.logsumexp.size() != static_cast<std::size_t>(n_q)) {
    throw std::invalid_argument(
        "flash_attention: forward result or d_output has incompatible shape");
  }
  return backward(q.data(), k.data(), v.data(),
                  forward_result.output.data(),
                  forward_result.logsumexp.data(), d_output.data(), n_q,
                  n_kv, head_dim, options);
}

}  // namespace flash_attention
