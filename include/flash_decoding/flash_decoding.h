#ifndef FLASH_DECODING_FLASH_DECODING_H
#define FLASH_DECODING_FLASH_DECODING_H

/*
 * FlashDecoding: split-K attention for the autoregressive decode phase.
 *
 * The query tensor contains exactly one token per request
 * (seq_len_q == 1).  The KV cache is paged: logical token positions are
 * translated through a per-request block table into physical pages.
 *
 * K and V use the canonical token-major page layout
 *
 *   [num_physical_blocks, block_size, num_kv_heads, head_dim]
 *
 * and are stored independently (k and v may point at different buffers).
 *
 * The implementation has two phases:
 *   1. Independent (batch, query_head, split) kernels each scan one
 *      contiguous logical KV interval and produce a local normalized
 *      output O_s plus LSE_s = log(sum(exp(score))).
 *   2. A (batch, query_head) reduction kernel combines the partials using
 *      only the scalar LSE values and the local outputs.
 *
 * All floating point accumulation is done in double.  A per-(request,
 * query_head) anchor logit is subtracted from all scores before the
 * exponentials.  This does not change softmax, but it keeps the scalar
 * LSE reduction accurate when all logits share a very large offset.
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

namespace flash_decoding {

inline constexpr std::size_t kAutoNumSplits = 0;
inline constexpr std::size_t kUnknownBlockTableLength =
    std::numeric_limits<std::size_t>::max();

const char* version() noexcept;

template <typename T>
struct PagedKvCache {
  static_assert(std::is_floating_point<T>::value,
                "PagedKvCache requires a floating point scalar type");

  const T* k = nullptr;
  const T* v = nullptr;
  std::size_t num_blocks = 0;
  std::size_t block_size = 0;
  std::size_t num_kv_heads = 0;
  std::size_t head_dim = 0;
};

struct Request {
  std::size_t kv_len = 0;

  /* Logical block i maps to physical page block_table[i]. */
  const std::int32_t* block_table = nullptr;

  /*
   * Number of entries available in block_table.  The default means
   * "not supplied"; in that case the table is trusted to have enough
   * entries.  Supplying a length enables an explicit bounds check.
   */
  std::size_t block_table_len = kUnknownBlockTableLength;
};

struct FlashDecodingConfig {
  /* Number of query heads.  KV heads come from PagedKvCache. */
  std::size_t num_q_heads = 0;

  /*
   * Multiplier applied to q dot k.  A value of 0 selects the usual
   * 1 / sqrt(head_dim).  Any other finite value is used verbatim.
   */
  double scale = 0.0;

  /*
   * Sliding-window attention, measured in KV tokens.  In decode the
   * current query is at kv_len - 1, so only positions
   * [max(0, kv_len - sliding_window), kv_len) participate.
   * 0 disables the window.
   */
  std::size_t sliding_window = 0;

  /*
   * Logit soft-capping: score <- cap * tanh(score / cap).
   * Non-positive values disable soft-capping.
   */
  double logit_softcap = 0.0;

  /*
   * 0 selects an automatic split count based on kv_len and
   * tokens_per_split, bounded by max_splits.  A positive value is used
   * verbatim, which is useful for reproducible tuning and tests.
   */
  std::size_t num_splits = kAutoNumSplits;
  std::size_t tokens_per_split = 256;
  std::size_t max_splits = 64;

  /* 0 selects std::thread::hardware_concurrency(). */
  std::size_t num_threads = 0;
};

/*
 * Public scheduling helper.  It uses the same rule as flash_decoding().
 */
inline std::size_t select_num_splits(std::size_t kv_len,
                                     const FlashDecodingConfig& config) noexcept {
  if (config.num_splits != kAutoNumSplits) {
    return config.num_splits;
  }
  if (kv_len == 0) {
    return 1;
  }

  const std::size_t chunk =
      config.tokens_per_split == 0 ? 256 : config.tokens_per_split;
  const std::size_t cap = config.max_splits == 0 ? 64 : config.max_splits;
  const std::size_t needed = 1 + (kv_len - 1) / chunk;
  return std::min(std::max<std::size_t>(needed, 1), cap == 0 ? 1 : cap);
}

namespace detail {

inline double effective_scale(double configured_scale,
                              std::size_t head_dim) {
  const double scale =
      configured_scale == 0.0
          ? 1.0 / std::sqrt(static_cast<double>(head_dim))
          : configured_scale;
  if (!std::isfinite(scale)) {
    throw std::invalid_argument("flash_decoding: scale must be finite");
  }
  return scale;
}

inline std::size_t effective_thread_count(std::size_t requested) noexcept {
  if (requested != 0) {
    return requested;
  }
  const unsigned int hardware = std::thread::hardware_concurrency();
  return hardware == 0 ? 1 : static_cast<std::size_t>(hardware);
}

inline std::size_t window_start(std::size_t kv_len,
                                std::size_t sliding_window) noexcept {
  if (sliding_window != 0 && kv_len > sliding_window) {
    return kv_len - sliding_window;
  }
  return 0;
}

/*
 * Balanced contiguous partition of [0, total).  The first (total % parts)
 * ranges receive one extra token.  Empty ranges are possible when
 * parts > total; they are valid and produce LSE_s = -inf.
 */
inline void split_bounds(std::size_t total, std::size_t index,
                         std::size_t parts, std::size_t& begin,
                         std::size_t& end) noexcept {
  const std::size_t base = total / parts;
  const std::size_t remainder = total % parts;
  const std::size_t extra_before = std::min(index, remainder);
  begin = index * base + extra_before;
  end = begin + base + (index < remainder ? 1 : 0);
}

inline double apply_softcap(double score, double cap) noexcept {
  if (cap > 0.0) {
    return cap * std::tanh(score / cap);
  }
  return score;
}

template <typename T>
inline double dot_query_key(const double* query, const T* key,
                            std::size_t head_dim) noexcept {
  double dot = 0.0;
  for (std::size_t d = 0; d < head_dim; ++d) {
    dot += query[d] * static_cast<double>(key[d]);
  }
  return dot;
}

template <typename T>
inline double logit_for_token(const double* query,
                              const T* kv_base,
                              std::size_t kv_head,
                              std::size_t head_dim,
                              std::size_t kv_head_stride,
                              double scale,
                              double softcap) noexcept {
  const T* key = kv_base + kv_head * kv_head_stride;
  const double score = dot_query_key(query, key, head_dim) * scale;
  return apply_softcap(score, softcap);
}

template <typename Body>
void parallel_for(std::size_t task_count, std::size_t requested_threads,
                  Body&& body) {
  if (task_count == 0) {
    return;
  }

  const std::size_t workers =
      std::min(std::max<std::size_t>(requested_threads, 1), task_count);
  if (workers == 1) {
    for (std::size_t i = 0; i < task_count; ++i) {
      body(i);
    }
    return;
  }

  std::atomic<std::size_t> next{0};
  std::vector<std::exception_ptr> errors(workers);
  std::vector<std::thread> threads;
  threads.reserve(workers);

  for (std::size_t worker = 0; worker < workers; ++worker) {
    threads.emplace_back([&, worker]() {
      try {
        for (;;) {
          const std::size_t index =
              next.fetch_add(1, std::memory_order_relaxed);
          if (index >= task_count) {
            break;
          }
          body(index);
        }
      } catch (...) {
        errors[worker] = std::current_exception();
        next.store(task_count, std::memory_order_relaxed);
      }
    });
  }

  for (std::size_t worker = 0; worker < workers; ++worker) {
    if (threads[worker].joinable()) {
      threads[worker].join();
    }
  }
  for (std::size_t worker = 0; worker < workers; ++worker) {
    if (errors[worker]) {
      std::rethrow_exception(errors[worker]);
    }
  }
}

struct SplitTask {
  std::size_t batch = 0;
  std::size_t head = 0;
  std::size_t split = 0;
  std::size_t partial = 0;
  std::size_t begin = 0;
  std::size_t end = 0;
};

}  // namespace detail

/*
 * Run split-K paged decode attention.
 *
 * queries: [batch_size, num_q_heads, head_dim]
 * output:  [batch_size, num_q_heads, head_dim]
 * lse_out: optional [batch_size, num_q_heads], natural-log softmax
 *          denominator for every (request, query head).  It is -inf when
 *          no KV token is visible.
 *
 * The GQA/MQA mapping is kv_head = q_head / (num_q_heads / num_kv_heads),
 * so num_q_heads must be divisible by num_kv_heads.  MHA and MQA are the
 * special cases group_size == 1 and group_size == num_q_heads.
 */
template <typename T>
void flash_decoding(const PagedKvCache<T>& cache, const T* queries,
                    const Request* requests, std::size_t batch_size,
                    const FlashDecodingConfig& config, T* output,
                    double* lse_out = nullptr) {
  static_assert(std::is_floating_point<T>::value,
                "flash_decoding requires a floating point scalar type");

  if (batch_size == 0) {
    return;
  }
  if (config.num_q_heads == 0 || cache.num_kv_heads == 0 ||
      cache.head_dim == 0 || cache.block_size == 0) {
    throw std::invalid_argument(
        "flash_decoding: head counts, head_dim and block_size must be "
        "non-zero");
  }
  if (config.num_q_heads % cache.num_kv_heads != 0) {
    throw std::invalid_argument(
        "flash_decoding: num_q_heads must be divisible by num_kv_heads");
  }
  if (requests == nullptr || queries == nullptr || output == nullptr) {
    throw std::invalid_argument(
        "flash_decoding: requests, queries and output must not be null");
  }
  if (!std::isfinite(config.scale) || std::isnan(config.logit_softcap) ||
      (config.logit_softcap > 0.0 &&
       !std::isfinite(config.logit_softcap))) {
    throw std::invalid_argument(
        "flash_decoding: scale/softcap must be finite");
  }

  const std::size_t num_heads = config.num_q_heads;
  const std::size_t head_dim = cache.head_dim;
  const std::size_t block_size = cache.block_size;
  const std::size_t kv_heads = cache.num_kv_heads;
  const std::size_t group_size = num_heads / kv_heads;
  const double scale = detail::effective_scale(config.scale, head_dim);
  const double softcap =
      config.logit_softcap > 0.0 ? config.logit_softcap : 0.0;
  const std::size_t threads =
      detail::effective_thread_count(config.num_threads);

  /*
   * Validate the page tables and cache bounds before launching workers.
   * This also makes the hot loop free of per-token checks.
   */
  bool needs_kv = false;
  for (std::size_t b = 0; b < batch_size; ++b) {
    const Request& request = requests[b];
    if (request.kv_len == 0) {
      continue;
    }
    needs_kv = true;
    const std::size_t needed_blocks =
        (request.kv_len - 1) / block_size + 1;
    if (request.block_table == nullptr) {
      throw std::invalid_argument(
          "flash_decoding: non-empty request has a null block table");
    }
    if (request.block_table_len != kUnknownBlockTableLength &&
        request.block_table_len < needed_blocks) {
      throw std::invalid_argument(
          "flash_decoding: block table is shorter than the KV length");
    }
    for (std::size_t i = 0; i < needed_blocks; ++i) {
      const std::int32_t physical = request.block_table[i];
      if (physical < 0 ||
          static_cast<std::size_t>(physical) >= cache.num_blocks) {
        throw std::invalid_argument(
            "flash_decoding: block table references an invalid page");
      }
    }
  }
  if (needs_kv && (cache.k == nullptr || cache.v == nullptr)) {
    throw std::invalid_argument(
        "flash_decoding: K/V pointers must not be null for non-empty "
        "requests");
  }

  /* Convert the single decode query per head to double once. */
  std::vector<double> query_double(batch_size * num_heads * head_dim);
  for (std::size_t i = 0; i < query_double.size(); ++i) {
    query_double[i] = static_cast<double>(queries[i]);
  }

  /* Per-request split counts and offsets into the partial buffers. */
  std::vector<std::size_t> split_count(batch_size, 1);
  std::vector<std::size_t> split_offset(batch_size, 0);
  std::size_t partial_count = 0;
  for (std::size_t b = 0; b < batch_size; ++b) {
    split_count[b] = select_num_splits(requests[b].kv_len, config);
    split_offset[b] = partial_count;
    partial_count += split_count[b] * num_heads;
  }

  std::vector<detail::SplitTask> tasks;
  tasks.reserve(partial_count);
  for (std::size_t b = 0; b < batch_size; ++b) {
    const std::size_t splits = split_count[b];
    for (std::size_t head = 0; head < num_heads; ++head) {
      for (std::size_t split = 0; split < splits; ++split) {
        detail::SplitTask task;
        task.batch = b;
        task.head = head;
        task.split = split;
        task.partial = split_offset[b] + head * splits + split;
        detail::split_bounds(requests[b].kv_len, split, splits, task.begin,
                             task.end);
        tasks.push_back(task);
      }
    }
  }

  const double neg_inf = -std::numeric_limits<double>::infinity();
  std::vector<double> partial_out(partial_count * head_dim, 0.0);
  std::vector<double> partial_lse(partial_count, neg_inf);

  /*
   * Choose a common, per-(request, query_head) anchor logit.  It is the
   * first visible score (the score at the sliding-window lower bound).
   * Subtracting it preserves softmax while preventing a huge common
   * offset from destroying precision in the LSE reduction.
   */
  std::vector<double> anchors(batch_size * num_heads, 0.0);
  detail::parallel_for(batch_size * num_heads, threads, [&](std::size_t index) {
    const std::size_t b = index / num_heads;
    const std::size_t head = index % num_heads;
    const Request& request = requests[b];
    if (request.kv_len == 0) {
      return;
    }
    const std::size_t kv_head = head / group_size;
    const std::size_t first = detail::window_start(
        request.kv_len, config.sliding_window);
    const std::size_t physical =
        static_cast<std::size_t>(request.block_table[first / block_size]);
    const std::size_t token_offset = first % block_size;
    const T* kv_base =
        cache.k +
        (physical * block_size * kv_heads + token_offset * kv_heads) *
            head_dim;
    const double* query =
        query_double.data() + (b * num_heads + head) * head_dim;
    const double anchor = detail::logit_for_token(
        query, kv_base, kv_head, head_dim, head_dim, scale, softcap);
    if (std::isfinite(anchor)) {
      anchors[index] = anchor;
    }
  });

  /* Phase 1: independent local attention over each logical KV split. */
  detail::parallel_for(tasks.size(), threads, [&](std::size_t task_index) {
    const detail::SplitTask& task = tasks[task_index];
    const Request& request = requests[task.batch];
    const double* query =
        query_double.data() + (task.batch * num_heads + task.head) * head_dim;
    const std::size_t kv_head = task.head / group_size;
    const double anchor = anchors[task.batch * num_heads + task.head];
    const std::size_t first_visible = detail::window_start(
        request.kv_len, config.sliding_window);
    const std::size_t begin = std::max(task.begin, first_visible);
    const std::size_t end = task.end;

    std::vector<double> accumulator(head_dim, 0.0);
    double running_max = neg_inf;
    double running_sum = 0.0;

    for (std::size_t j = begin; j < end; ++j) {
      const std::size_t physical =
          static_cast<std::size_t>(request.block_table[j / block_size]);
      const std::size_t token_offset = j % block_size;
      const T* kv_base =
          cache.k +
          (physical * block_size * kv_heads + token_offset * kv_heads) *
              head_dim;
      const T* value_base =
          cache.v +
          (physical * block_size * kv_heads + token_offset * kv_heads) *
              head_dim;

      const double score = detail::apply_softcap(
          detail::dot_query_key(
              query, kv_base + kv_head * head_dim, head_dim) *
              scale,
          softcap);
      const double shifted = score - anchor;
      if (shifted == neg_inf) {
        continue;
      }

      if (shifted > running_max) {
        const double alpha =
            running_max == neg_inf ? 0.0 : std::exp(running_max - shifted);
        running_sum = running_sum * alpha + 1.0;
        const T* value = value_base + kv_head * head_dim;
        for (std::size_t d = 0; d < head_dim; ++d) {
          accumulator[d] =
              accumulator[d] * alpha + static_cast<double>(value[d]);
        }
        running_max = shifted;
      } else {
        /*
         * Both maxima can only be +inf in this branch.  Real-valued input
         * data never reaches it because scores are finite doubles, but
         * handling it keeps the kernel NaN-free for unusual inputs.
         */
        if (std::isinf(shifted) && std::isinf(running_max)) {
          const T* value = value_base + kv_head * head_dim;
          running_sum += 1.0;
          for (std::size_t d = 0; d < head_dim; ++d) {
            accumulator[d] += static_cast<double>(value[d]);
          }
          continue;
        }
        const double probability = std::exp(shifted - running_max);
        running_sum += probability;
        const T* value = value_base + kv_head * head_dim;
        for (std::size_t d = 0; d < head_dim; ++d) {
          accumulator[d] +=
              probability * static_cast<double>(value[d]);
        }
      }
    }

    const std::size_t partial_base = task.partial * head_dim;
    if (running_sum > 0.0) {
      const double inverse_sum = 1.0 / running_sum;
      partial_lse[task.partial] = running_max + std::log(running_sum);
      for (std::size_t d = 0; d < head_dim; ++d) {
        partial_out[partial_base + d] = accumulator[d] * inverse_sum;
      }
    } else {
      partial_lse[task.partial] = neg_inf;
    }
  });

  /* Phase 2: reduce the scalar LSEs and partial outputs. */
  detail::parallel_for(batch_size * num_heads, threads, [&](std::size_t index) {
    const std::size_t b = index / num_heads;
    const std::size_t head = index % num_heads;
    const std::size_t splits = split_count[b];
    const std::size_t base = split_offset[b] + head * splits;

    double global_max = neg_inf;
    std::size_t infinite_count = 0;
    for (std::size_t s = 0; s < splits; ++s) {
      const double lse = partial_lse[base + s];
      if (lse > global_max) {
        global_max = lse;
      }
      if (std::isinf(lse) && lse > 0.0) {
        ++infinite_count;
      }
    }

    double global_lse = neg_inf;
    if (global_max == neg_inf) {
      /* Every split is masked out, e.g. an empty request. */
      for (std::size_t d = 0; d < head_dim; ++d) {
        output[index * head_dim + d] = static_cast<T>(0.0);
      }
    } else if (std::isinf(global_max)) {
      /*
       * A +inf partial LSE can only come from +inf logits.  Distribute
       * the weight equally among the infinite splits instead of
       * evaluating exp(inf - inf), which would produce NaN.
       */
      const double weight =
          infinite_count == 0
              ? 0.0
              : 1.0 / static_cast<double>(infinite_count);
      for (std::size_t d = 0; d < head_dim; ++d) {
        double sum = 0.0;
        for (std::size_t s = 0; s < splits; ++s) {
          if (std::isinf(partial_lse[base + s]) &&
              partial_lse[base + s] > 0.0) {
            sum += partial_out[(base + s) * head_dim + d];
          }
        }
        output[index * head_dim + d] = static_cast<T>(sum * weight);
      }
      global_lse = std::numeric_limits<double>::infinity();
    } else {
      double denominator = 0.0;
      std::vector<double> weights(splits, 0.0);
      for (std::size_t s = 0; s < splits; ++s) {
        const double lse = partial_lse[base + s];
        if (lse != neg_inf) {
          const double weight = std::exp(lse - global_max);
          weights[s] = weight;
          denominator += weight;
        }
      }
      const double global_max_shifted =
          global_max + std::log(denominator);
      const double anchor = anchors[index];
      global_lse = anchor + global_max_shifted;

      for (std::size_t d = 0; d < head_dim; ++d) {
        double sum = 0.0;
        for (std::size_t s = 0; s < splits; ++s) {
          if (weights[s] != 0.0) {
            sum += weights[s] * partial_out[(base + s) * head_dim + d];
          }
        }
        output[index * head_dim + d] =
            static_cast<T>(sum / denominator);
      }
    }

    if (lse_out != nullptr) {
      lse_out[index] = global_lse;
    }
  });
}

/*
 * Vector convenience overload.  Sizes are checked before delegating to
 * the pointer API.
 */
template <typename T>
void flash_decoding(const PagedKvCache<T>& cache,
                    const std::vector<T>& queries,
                    const std::vector<Request>& requests,
                    const FlashDecodingConfig& config, std::vector<T>& output,
                    std::vector<double>* lse_out = nullptr) {
  const std::size_t required =
      requests.size() * config.num_q_heads * cache.head_dim;
  if (queries.size() < required) {
    throw std::invalid_argument(
        "flash_decoding: queries vector is too small");
  }
  output.assign(required, static_cast<T>(0.0));
  if (lse_out != nullptr) {
    lse_out->assign(requests.size() * config.num_q_heads,
                    -std::numeric_limits<double>::infinity());
  }
  flash_decoding(cache, queries.data(), requests.data(), requests.size(),
                 config, output.data(),
                 lse_out == nullptr ? nullptr : lse_out->data());
}

}  // namespace flash_decoding

#endif  // FLASH_DECODING_FLASH_DECODING_H
