#include <flash_decoding.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using flash_decoding::FlashDecodingConfig;

int failures = 0;

void check(bool condition, const std::string& message) {
  if (!condition) {
    ++failures;
    std::cerr << "FAIL: " << message << '\n';
  }
}

double output_tolerance(bool wide_scalar) {
  return wide_scalar ? 1e-5 : 1e-10;
}

template <typename T>
struct Scenario {
  std::size_t batch = 0;
  std::size_t q_heads = 0;
  std::size_t kv_heads = 0;
  std::size_t head_dim = 0;
  std::size_t block_size = 0;
  std::size_t num_blocks = 0;

  std::vector<std::size_t> lengths;
  std::vector<std::size_t> table_offsets;
  std::vector<std::size_t> table_lengths;

  std::vector<T> q;
  std::vector<T> k;
  std::vector<T> v;
  std::vector<std::int32_t> table_storage;

  FlashDecodingConfig base_config;

  flash_decoding::PagedKvCache<T> cache_view() const {
    flash_decoding::PagedKvCache<T> cache;
    cache.k = k.data();
    cache.v = v.data();
    cache.num_blocks = num_blocks;
    cache.block_size = block_size;
    cache.num_kv_heads = kv_heads;
    cache.head_dim = head_dim;
    return cache;
  }

  std::vector<flash_decoding::Request> make_requests() const {
    std::vector<flash_decoding::Request> requests(batch);
    for (std::size_t b = 0; b < batch; ++b) {
      requests[b].kv_len = lengths[b];
      requests[b].block_table_len = table_lengths[b];
      if (lengths[b] == 0 || table_storage.empty()) {
        requests[b].block_table = nullptr;
      } else {
        requests[b].block_table =
            table_storage.data() + table_offsets[b];
      }
    }
    return requests;
  }
};

template <typename T>
std::size_t kv_linear_index(const Scenario<T>& scenario, std::size_t page,
                            std::size_t token, std::size_t kv_head,
                            std::size_t d) {
  return ((page * scenario.block_size + token) * scenario.kv_heads +
          kv_head) * scenario.head_dim +
         d;
}

template <typename T>
Scenario<T> make_random_scenario(const std::vector<std::size_t>& lengths,
                                 std::size_t q_heads, std::size_t kv_heads,
                                 std::size_t head_dim, std::size_t block_size,
                                 std::uint32_t seed) {
  Scenario<T> scenario;
  scenario.batch = lengths.size();
  scenario.q_heads = q_heads;
  scenario.kv_heads = kv_heads;
  scenario.head_dim = head_dim;
  scenario.block_size = block_size;
  scenario.lengths = lengths;

  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> random_value(-1.0, 1.0);

  std::size_t required_blocks = 0;
  for (std::size_t length : lengths) {
    const std::size_t blocks = length == 0 ? 0 : (length - 1) / block_size + 1;
    scenario.table_offsets.push_back(scenario.table_storage.size());
    scenario.table_lengths.push_back(blocks);
    required_blocks += blocks;
    scenario.table_storage.resize(required_blocks);
  }

  scenario.num_blocks = required_blocks + 4;
  const std::size_t page_elements =
      block_size * kv_heads * head_dim;
  scenario.k.resize(scenario.num_blocks * page_elements);
  scenario.v.resize(scenario.num_blocks * page_elements);
  for (std::size_t i = 0; i < scenario.k.size(); ++i) {
    scenario.k[i] = static_cast<T>(random_value(rng));
    scenario.v[i] = static_cast<T>(random_value(rng));
  }

  std::vector<std::int32_t> permutation(scenario.num_blocks);
  std::iota(permutation.begin(), permutation.end(), std::int32_t{0});
  std::shuffle(permutation.begin(), permutation.end(), rng);

  std::size_t page_cursor = 0;
  for (std::size_t b = 0; b < scenario.batch; ++b) {
    for (std::size_t page = 0; page < scenario.table_lengths[b]; ++page) {
      scenario.table_storage[scenario.table_offsets[b] + page] =
          permutation[page_cursor++];
    }
  }

  scenario.q.resize(scenario.batch * q_heads * head_dim);
  for (std::size_t i = 0; i < scenario.q.size(); ++i) {
    scenario.q[i] = static_cast<T>(random_value(rng));
  }

  scenario.base_config.num_q_heads = q_heads;
  scenario.base_config.num_threads = 4;
  return scenario;
}

template <typename T>
double reference_score(const Scenario<T>& scenario, const T* query,
                       std::size_t page, std::size_t token,
                       std::size_t kv_head, double scale, double softcap) {
  const std::size_t base = kv_linear_index(
      scenario, page, token, kv_head, 0);
  double dot = 0.0;
  for (std::size_t d = 0; d < scenario.head_dim; ++d) {
    dot += static_cast<double>(query[d]) *
           static_cast<double>(scenario.k[base + d]);
  }
  const double score = dot * scale;
  return softcap > 0.0 ? softcap * std::tanh(score / softcap) : score;
}

struct ReferenceResult {
  std::vector<double> output;
  std::vector<double> lse;
};

template <typename T>
ReferenceResult reference_decode(const Scenario<T>& scenario,
                                 const FlashDecodingConfig& config) {
  const std::size_t num_heads = scenario.q_heads;
  const std::size_t head_dim = scenario.head_dim;
  const std::size_t kv_heads = scenario.kv_heads;
  const std::size_t group_size = num_heads / kv_heads;
  const std::size_t length = scenario.batch;

  const double scale =
      config.scale == 0.0
          ? 1.0 / std::sqrt(static_cast<double>(head_dim))
          : config.scale;
  const double softcap =
      config.logit_softcap > 0.0 ? config.logit_softcap : 0.0;
  const double neg_inf = -std::numeric_limits<double>::infinity();

  ReferenceResult result;
  result.output.assign(length * num_heads * head_dim, 0.0);
  result.lse.assign(length * num_heads, neg_inf);

  const auto requests = scenario.make_requests();
  for (std::size_t b = 0; b < length; ++b) {
    const std::size_t kv_len = requests[b].kv_len;
    const std::size_t first_visible = flash_decoding::detail::window_start(
        kv_len, config.sliding_window);
    for (std::size_t head = 0; head < num_heads; ++head) {
      const std::size_t index = b * num_heads + head;
      const T* query = scenario.q.data() + index * head_dim;
      const std::size_t kv_head = head / group_size;
      if (kv_len == 0 || first_visible >= kv_len) {
        continue;
      }

      double maximum = neg_inf;
      for (std::size_t j = first_visible; j < kv_len; ++j) {
        const std::size_t page =
            static_cast<std::size_t>(requests[b].block_table[j /
                                                               scenario
                                                                   .block_size]);
        const std::size_t token = j % scenario.block_size;
        const double score = reference_score(
            scenario, query, page, token, kv_head, scale, softcap);
        maximum = std::max(maximum, score);
      }

      if (maximum == neg_inf) {
        continue;
      }

      double denominator = 0.0;
      std::vector<double> accumulator(head_dim, 0.0);
      for (std::size_t j = first_visible; j < kv_len; ++j) {
        const std::size_t page =
            static_cast<std::size_t>(requests[b].block_table[j /
                                                               scenario
                                                                   .block_size]);
        const std::size_t token = j % scenario.block_size;
        const double score = reference_score(
            scenario, query, page, token, kv_head, scale, softcap);
        const double probability = std::exp(score - maximum);
        denominator += probability;
        const std::size_t value_base =
            kv_linear_index(scenario, page, token, kv_head, 0);
        for (std::size_t d = 0; d < head_dim; ++d) {
          accumulator[d] +=
              probability * static_cast<double>(scenario.v[value_base + d]);
        }
      }

      result.lse[index] = maximum + std::log(denominator);
      for (std::size_t d = 0; d < head_dim; ++d) {
        result.output[index * head_dim + d] =
            accumulator[d] / denominator;
      }
    }
  }
  return result;
}

template <typename T>
struct FlashResult {
  std::vector<T> output;
  std::vector<double> lse;
};

template <typename T>
FlashResult<T> run_flash(const Scenario<T>& scenario,
                         const FlashDecodingConfig& config) {
  const auto cache = scenario.cache_view();
  const auto requests = scenario.make_requests();
  FlashResult<T> result;
  result.output.resize(scenario.batch * scenario.q_heads * scenario.head_dim);
  result.lse.resize(scenario.batch * scenario.q_heads,
                    -std::numeric_limits<double>::infinity());
  flash_decoding::flash_decoding(
      cache, scenario.q.data(), requests.data(), scenario.batch, config,
      result.output.data(), result.lse.data());
  return result;
}

template <typename T>
double max_output_difference(const FlashResult<T>& a,
                             const FlashResult<T>& b) {
  double maximum = 0.0;
  for (std::size_t i = 0; i < a.output.size(); ++i) {
    const double difference =
        std::abs(static_cast<double>(a.output[i]) -
                 static_cast<double>(b.output[i]));
    maximum = std::max(maximum, difference);
  }
  return maximum;
}

template <typename T>
FlashResult<T> verify_case(const Scenario<T>& scenario,
                           const FlashDecodingConfig& config,
                           const std::string& label,
                           double output_tol, double lse_tol) {
  const auto actual = run_flash(scenario, config);
  const auto expected = reference_decode(scenario, config);

  double max_error = 0.0;
  std::size_t checked = 0;
  for (std::size_t i = 0; i < actual.output.size(); ++i) {
    const double got = static_cast<double>(actual.output[i]);
    const double want = expected.output[i];
    if (!std::isfinite(got)) {
      check(false, label + ": non-finite output at index " +
                       std::to_string(i));
      break;
    }
    const double error = std::abs(got - want);
    max_error = std::max(max_error, error);
    if (error > output_tol) {
      check(false, label + ": output error " + std::to_string(error) +
                       " exceeds " + std::to_string(output_tol) +
                       " at index " + std::to_string(i));
      break;
    }
    ++checked;
  }
  check(checked == actual.output.size(),
        label + ": output comparison did not complete");

  for (std::size_t i = 0; i < actual.lse.size(); ++i) {
    const double got = actual.lse[i];
    const double want = expected.lse[i];
    if (want == -std::numeric_limits<double>::infinity()) {
      check(got == -std::numeric_limits<double>::infinity(),
            label + ": expected -inf LSE");
    } else {
      const double error = std::abs(got - want);
      if (error > lse_tol) {
        check(false, label + ": LSE error " + std::to_string(error) +
                         " exceeds " + std::to_string(lse_tol) +
                         " at index " + std::to_string(i));
        break;
      }
    }
  }

  std::cout << std::left << std::setw(44) << label << " max output error "
            << std::scientific << std::setprecision(3) << max_error << '\n';
  return actual;
}

void test_scheduler() {
  std::cout << "\n[split scheduler]\n";
  FlashDecodingConfig config;
  config.tokens_per_split = 256;
  config.max_splits = 64;

  check(flash_decoding::select_num_splits(0, config) == 1,
        "empty request should use one split");
  check(flash_decoding::select_num_splits(1, config) == 1,
        "short request should use one split");
  check(flash_decoding::select_num_splits(1024, config) == 4,
        "1024 tokens should use four splits");
  check(flash_decoding::select_num_splits(4096, config) == 16,
        "4096 tokens should use sixteen splits");
  check(flash_decoding::select_num_splits(131072, config) == 64,
        "128K tokens should hit the split cap");

  config.num_splits = 7;
  check(flash_decoding::select_num_splits(3, config) == 7,
        "forced split count should be honored");
}

template <typename T>
void test_mixed_lengths() {
  std::cout << "\n[mixed lengths, GQA, paged KV]\n";
  const auto scenario = make_random_scenario<T>(
      {1, 7, 64, 129, 513, 1031}, 8, 2, 16, 16, 12345U);
  const double tolerance = output_tolerance(sizeof(T) == 4);

  std::vector<FlashResult<T>> results;
  for (std::size_t split : {std::size_t{1}, std::size_t{4},
                            std::size_t{16}, std::size_t{64}}) {
    FlashDecodingConfig config = scenario.base_config;
    config.num_splits = split;
    const std::string label = "mixed lengths, splits=" +
                              std::to_string(split);
    results.push_back(
        verify_case(scenario, config, label, tolerance, 1e-6));
  }

  FlashDecodingConfig automatic = scenario.base_config;
  automatic.num_splits = flash_decoding::kAutoNumSplits;
  const auto auto_result = verify_case(scenario, automatic, "mixed lengths, auto",
                                       tolerance, 1e-6);

  double split_consistency = 0.0;
  for (const auto& result : results) {
    split_consistency =
        std::max(split_consistency, max_output_difference(result, auto_result));
  }
  check(split_consistency <= tolerance,
        "split counts disagree by " + std::to_string(split_consistency));
}

template <typename T>
void test_head_layouts() {
  std::cout << "\n[MHA / GQA / MQA head mapping]\n";
  const std::vector<std::size_t> lengths{3, 31, 257, 777};
  const double tolerance = output_tolerance(sizeof(T) == 4);

  struct Layout {
    std::size_t q_heads;
    std::size_t kv_heads;
    const char* name;
  };
  const Layout layouts[] = {{4, 4, "MHA"}, {8, 2, "GQA"}, {8, 1, "MQA"}};

  for (const Layout& layout : layouts) {
    const auto scenario = make_random_scenario<T>(
        lengths, layout.q_heads, layout.kv_heads, 12, 16,
        static_cast<std::uint32_t>(999 + layout.q_heads));
    for (std::size_t split : {std::size_t{1}, std::size_t{4},
                              std::size_t{16}, std::size_t{64}}) {
      FlashDecodingConfig config = scenario.base_config;
      config.num_splits = split;
      verify_case(scenario, config,
                  std::string(layout.name) + ", splits=" +
                      std::to_string(split),
                  tolerance, 1e-6);
    }
  }
}

template <typename T>
void test_thread_determinism() {
  std::cout << "\n[thread-count determinism]\n";
  const auto scenario = make_random_scenario<T>(
      {17, 128, 509, 1024}, 8, 2, 16, 32, 777U);
  const double tolerance = output_tolerance(sizeof(T) == 4);

  FlashDecodingConfig serial = scenario.base_config;
  serial.num_splits = 64;
  serial.num_threads = 1;
  const auto serial_result =
      verify_case(scenario, serial, "single thread, splits=64", tolerance, 1e-6);

  for (std::size_t threads : {std::size_t{2}, std::size_t{4},
                              std::size_t{16}}) {
    FlashDecodingConfig parallel = scenario.base_config;
    parallel.num_splits = 64;
    parallel.num_threads = threads;
    const auto parallel_result =
        verify_case(scenario, parallel,
                    std::to_string(threads) + " threads, splits=64",
                    tolerance, 1e-6);
    check(max_output_difference(serial_result, parallel_result) <= 1e-12,
          "thread count changed output");
  }
}

template <typename T>
void test_sliding_window() {
  std::cout << "\n[sliding window across split boundaries]\n";
  const auto scenario = make_random_scenario<T>(
      {1, 37, 100, 257, 1000, 1025}, 8, 2, 16, 16, 31415U);
  const double tolerance = output_tolerance(sizeof(T) == 4);

  for (std::size_t window : {std::size_t{1}, std::size_t{13},
                             std::size_t{37}, std::size_t{333}}) {
    for (std::size_t split : {std::size_t{1}, std::size_t{4},
                              std::size_t{16}, std::size_t{64}}) {
      FlashDecodingConfig config = scenario.base_config;
      config.sliding_window = window;
      config.num_splits = split;
      verify_case(scenario, config,
                  "window=" + std::to_string(window) + ", splits=" +
                      std::to_string(split),
                  tolerance, 1e-6);
    }
  }

  /*
   * With a one-token window every earlier split is fully masked and has
   * LSE_s = -inf.  The result must be exactly the last token's V.
   */
  FlashDecodingConfig config = scenario.base_config;
  config.sliding_window = 1;
  config.num_splits = 64;
  const auto requests = scenario.make_requests();
  const auto result = run_flash(scenario, config);
  const auto cache = scenario.cache_view();
  for (std::size_t b = 0; b < scenario.batch; ++b) {
    const std::size_t kv_len = requests[b].kv_len;
    if (kv_len == 0) {
      continue;
    }
    const std::size_t last = kv_len - 1;
    const std::size_t page = static_cast<std::size_t>(
        requests[b].block_table[last / scenario.block_size]);
    const std::size_t token = last % scenario.block_size;
    for (std::size_t head = 0; head < scenario.q_heads; ++head) {
      const std::size_t kv_head = head / (scenario.q_heads / scenario.kv_heads);
      const std::size_t value_base =
          kv_linear_index(scenario, page, token, kv_head, 0);
      for (std::size_t d = 0; d < scenario.head_dim; ++d) {
        const double expected =
            static_cast<double>(scenario.v[value_base + d]);
        const double actual = static_cast<double>(
            result.output[(b * scenario.q_heads + head) * scenario.head_dim +
                          d]);
        if (std::abs(expected - actual) > 1e-12) {
          check(false, "one-token window did not reduce to V[last]");
          return;
        }
      }
    }
  }
  (void)cache;
}

template <typename T>
void test_fully_masked_and_empty() {
  std::cout << "\n[empty requests and fully masked splits]\n";
  const auto scenario = make_random_scenario<T>(
      {0, 1, 4, 600}, 4, 1, 8, 16, 2718U);
  const double tolerance = output_tolerance(sizeof(T) == 4);

  for (std::size_t split : {std::size_t{1}, std::size_t{4},
                            std::size_t{16}, std::size_t{64}}) {
    FlashDecodingConfig config = scenario.base_config;
    config.num_splits = split;
    config.sliding_window = 1;
    const auto actual =
        verify_case(scenario, config,
                    "empty/masked, splits=" + std::to_string(split),
                    tolerance, 1e-6);

    for (std::size_t head = 0; head < scenario.q_heads; ++head) {
      const std::size_t index = head;
      for (std::size_t d = 0; d < scenario.head_dim; ++d) {
        check(actual.output[index * scenario.head_dim + d] == static_cast<T>(0),
              "empty request should produce a zero output");
      }
      check(actual.lse[index] == -std::numeric_limits<double>::infinity(),
            "empty request should produce LSE=-inf");
    }
  }
}

template <typename T>
void test_extreme_logits() {
  std::cout << "\n[extreme positive/negative logits]\n";
  auto scenario = make_random_scenario<T>(
      {1, 64, 257, 1025}, 4, 1, 2, 16, 5566U);
  const double tolerance = output_tolerance(sizeof(T) == 4);

  /*
   * q[0] is +/-1e6 and K[:, 0] is 1.0, so every logit is +/-1e6 plus a
   * small O(1) variation from the second dimension.  This would lose
   * precision if a split stored its absolute LSE naively.
   */
  const double offset = 1e6;
  for (std::size_t h = 0; h < scenario.q_heads; ++h) {
    const double sign = h < 2 ? 1.0 : -1.0;
    scenario.q[h * 2 + 0] = static_cast<T>(sign * offset);
    scenario.q[h * 2 + 1] = static_cast<T>(1.0);
  }
  for (std::size_t page = 0; page < scenario.num_blocks; ++page) {
    for (std::size_t token = 0; token < scenario.block_size; ++token) {
      const std::size_t base = kv_linear_index(scenario, page, token, 0, 0);
      scenario.k[base + 0] = static_cast<T>(1.0);
      scenario.k[base + 1] =
          static_cast<T>(std::sin(static_cast<double>(page * 31 + token)) *
                         3.0);
    }
  }

  for (std::size_t split : {std::size_t{1}, std::size_t{4},
                            std::size_t{16}, std::size_t{64}}) {
    FlashDecodingConfig config = scenario.base_config;
    config.scale = 1.0;
    config.num_splits = split;
    verify_case(scenario, config,
                "extreme offset, splits=" + std::to_string(split),
                tolerance, 1e-5);
  }
}

template <typename T>
void test_softcap() {
  std::cout << "\n[logit soft-capping]\n";
  auto scenario = make_random_scenario<T>(
      {64, 513, 4097}, 4, 1, 2, 16, 8765U);
  const double tolerance = output_tolerance(sizeof(T) == 4);

  for (std::size_t h = 0; h < scenario.q_heads; ++h) {
    scenario.q[h * 2 + 0] = static_cast<T>(10.0);
    scenario.q[h * 2 + 1] = static_cast<T>(1.0);
  }
  for (std::size_t page = 0; page < scenario.num_blocks; ++page) {
    for (std::size_t token = 0; token < scenario.block_size; ++token) {
      const std::size_t base = kv_linear_index(scenario, page, token, 0, 0);
      scenario.k[base + 0] = static_cast<T>(1.0);
      scenario.k[base + 1] =
          static_cast<T>(std::cos(static_cast<double>(page * 17 + token)) *
                         3.0);
    }
  }

  for (std::size_t split : {std::size_t{1}, std::size_t{4},
                            std::size_t{16}, std::size_t{64}}) {
    FlashDecodingConfig config = scenario.base_config;
    config.scale = 1.0;
    config.logit_softcap = 10.0;
    config.num_splits = split;
    verify_case(scenario, config,
                "softcap=10, splits=" + std::to_string(split), tolerance,
                1e-5);
  }

  /*
   * Raw logits near 1e40: exp() would overflow immediately, while the
   * capped logits are bounded by +/-cap.
   */
  auto huge = make_random_scenario<T>({128, 1025}, 4, 1, 2, 16, 4321U);
  for (std::size_t h = 0; h < huge.q_heads; ++h) {
    const double sign = h < 2 ? 1.0 : -1.0;
    huge.q[h * 2 + 0] = static_cast<T>(sign * 1e20);
    huge.q[h * 2 + 1] = static_cast<T>(1.0);
  }
  for (std::size_t page = 0; page < huge.num_blocks; ++page) {
    for (std::size_t token = 0; token < huge.block_size; ++token) {
      const std::size_t base = kv_linear_index(huge, page, token, 0, 0);
      huge.k[base + 0] = static_cast<T>(1e20);
      huge.k[base + 1] = static_cast<T>(0.5);
    }
  }
  for (std::size_t split : {std::size_t{1}, std::size_t{16},
                            std::size_t{64}}) {
    FlashDecodingConfig config = huge.base_config;
    config.scale = 1.0;
    config.logit_softcap = 30.0;
    config.num_splits = split;
    const auto result =
        verify_case(huge, config,
                    "softcap=30, raw=1e40, splits=" +
                        std::to_string(split),
                    tolerance, 1e-5);
    for (std::size_t i = 0; i < result.output.size(); ++i) {
      check(std::isfinite(static_cast<double>(result.output[i])),
            "soft-capped output must be finite");
    }
  }
}

template <typename T>
void test_long_context_128k() {
  std::cout << "\n[128K context]\n";
  const auto scenario = make_random_scenario<T>(
      {131072, 1, 777}, 4, 1, 8, 16, 90210U);
  const double tolerance = output_tolerance(sizeof(T) == 4);

  for (std::size_t split : {std::size_t{1}, std::size_t{4},
                            std::size_t{16}, std::size_t{64}}) {
    FlashDecodingConfig config = scenario.base_config;
    config.num_splits = split;
    verify_case(scenario, config,
                "128K, splits=" + std::to_string(split), tolerance, 1e-5);
  }

  FlashDecodingConfig automatic = scenario.base_config;
  automatic.num_splits = flash_decoding::kAutoNumSplits;
  verify_case(scenario, automatic, "128K, auto", tolerance, 1e-5);
}

template <typename T>
void test_vector_overload() {
  std::cout << "\n[vector overload and double precision]\n";
  const auto scenario = make_random_scenario<T>(
      {3, 65, 321}, 4, 2, 16, 16, 5150U);
  const auto cache = scenario.cache_view();
  const auto requests = scenario.make_requests();
  FlashDecodingConfig config = scenario.base_config;
  config.num_splits = 16;

  std::vector<T> output;
  std::vector<double> lse;
  flash_decoding::flash_decoding(cache, scenario.q, requests, config, output,
                                 &lse);
  const auto expected = reference_decode(scenario, config);
  const double tolerance = output_tolerance(sizeof(T) == 4);
  double max_error = 0.0;
  for (std::size_t i = 0; i < output.size(); ++i) {
    max_error = std::max(
        max_error, std::abs(static_cast<double>(output[i]) -
                            expected.output[i]));
  }
  check(max_error <= tolerance, "vector overload differs from reference");
  std::cout << std::left << std::setw(44) << "vector overload"
            << " max output error " << std::scientific
            << std::setprecision(3) << max_error << '\n';
}

template <typename T>
void test_invalid_arguments() {
  std::cout << "\n[argument validation]\n";
  auto scenario = make_random_scenario<T>({5, 33}, 4, 2, 8, 16, 2468U);
  const auto cache = scenario.cache_view();
  auto requests = scenario.make_requests();
  std::vector<T> output(
      scenario.batch * scenario.q_heads * scenario.head_dim);

  FlashDecodingConfig bad_heads = scenario.base_config;
  bad_heads.num_q_heads = 3;
  bool threw = false;
  try {
    flash_decoding::flash_decoding(cache, scenario.q.data(), requests.data(),
                                   scenario.batch, bad_heads, output.data());
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  check(threw, "non-divisible head counts must be rejected");

  flash_decoding::Request bad_request = requests[1];
  bad_request.block_table_len = 0;
  requests[1] = bad_request;
  threw = false;
  try {
    flash_decoding::flash_decoding(cache, scenario.q.data(), requests.data(),
                                   scenario.batch, scenario.base_config,
                                   output.data());
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  check(threw, "short block table must be rejected");

  auto invalid_table = scenario.make_requests();
  std::vector<std::int32_t> table(2, -1);
  invalid_table[0].block_table = table.data();
  invalid_table[0].block_table_len = table.size();
  threw = false;
  try {
    flash_decoding::flash_decoding(cache, scenario.q.data(),
                                   invalid_table.data(), scenario.batch,
                                   scenario.base_config, output.data());
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  check(threw, "negative physical page must be rejected");
}

}  // namespace

int main() {
  std::cout << "flash_decoding " << flash_decoding::version() << '\n';
  test_scheduler();

  test_mixed_lengths<float>();
  test_head_layouts<float>();
  test_thread_determinism<float>();
  test_sliding_window<float>();
  test_fully_masked_and_empty<float>();
  test_extreme_logits<float>();
  test_softcap<float>();
  test_long_context_128k<float>();
  test_vector_overload<float>();
  test_invalid_arguments<float>();
  test_vector_overload<double>();

  if (failures == 0) {
    std::cout << "\nAll tests passed.\n";
    return 0;
  }
  std::cerr << "\n" << failures << " test(s) failed.\n";
  return 1;
}
