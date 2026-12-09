// 随机畸形嵌套回归：以固定种子生成任意嵌套盒树与伪造长度（含 64 位回绕
// 值），随机截断/变异，并以任意边界切块喂给迭代解析器。
//
// 设计目标：
//   - 在 ASan/UBSan 编译下运行数十万次解析，零内存错误、零崩溃；
//   - 每次解析后校验报告与观察者不变量；
//   - 统计拒绝路径耗时，佐证微秒级拒绝。
//
// 用法：boxstream_random_regression [--iterations N] [--seed S]

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "box_builder.hpp"

namespace {

using namespace boxtest;
using boxstream::ErrorCode;

class Rng {
 public:
  explicit Rng(std::uint64_t seed) : state_(seed != 0 ? seed : 0x9e3779b97f4a7c15ULL) {}

  std::uint64_t next_u64() noexcept {
    std::uint64_t x = state_;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state_ = x;
    return x * 0x2545F4914F6CDD1DULL;
  }

  std::uint32_t uniform_u32(std::uint32_t bound) noexcept {
    if (bound == 0) return 0;
    return static_cast<std::uint32_t>(next_u64() % bound);
  }

  bool chance(std::uint32_t percent) noexcept {
    return uniform_u32(100) < percent;
  }

 private:
  std::uint64_t state_;
};

void copy_tag(const char src[4], char dst[4]) noexcept {
  for (int i = 0; i < 4; ++i) dst[i] = src[i];
}

std::uint32_t random_size_field(Rng& rng) {
  switch (rng.uniform_u32(5)) {
    case 0: return rng.uniform_u32(12);            // 0..11：过小
    case 1: return rng.uniform_u32(256);            // 0..255
    case 2: return 1U + rng.uniform_u32(64);         // 哨兵附近
    case 3: return 0x80000000U + rng.uniform_u32(0x80000000U);  // 高位置 1
    default: return static_cast<std::uint32_t>(rng.next_u64());
  }
}

std::uint64_t random_evil_largesize(Rng& rng, std::size_t body_size) {
  switch (rng.uniform_u32(7)) {
    case 0: return 16ULL + static_cast<std::uint64_t>(body_size);  // 正确值
    case 1: return rng.uniform_u32(16);                           // 小于头
    case 2: return rng.next_u64();                                 // 任意 64 位
    case 3: return UINT64_MAX;                                     // 回绕极值
    case 4: return UINT64_MAX - rng.uniform_u32(64);              // 临界回绕
    case 5: return 0x7FFFFFFFFFFFFFFFULL;
    default: return rng.uniform_u32(1000);
  }
}

const char* const kContainerTags[] = {"moov", "trak", "mdia", "minf", "stbl",
                                      "meta", "stsd", "dref", "cntr", "nest"};
const char* const kLeafTags[] = {"mvhd", "tkhd", "mdhd", "hdlr", "free",
                                 "mdat", "avcC", "avc1", "stts", "url "};

void pick_tag(Rng& rng, bool container, char tag[4]) {
  if (rng.chance(15)) {
    for (int i = 0; i < 4; ++i) {
      tag[i] = static_cast<char>(rng.next_u64() & 0xFFU);
    }
    return;
  }
  if (container) {
    copy_tag(kContainerTags[rng.uniform_u32(
                 static_cast<std::uint32_t>(sizeof(kContainerTags) /
                                             sizeof(kContainerTags[0])))],
             tag);
  } else {
    copy_tag(kLeafTags[rng.uniform_u32(
                 static_cast<std::uint32_t>(sizeof(kLeafTags) /
                                             sizeof(kLeafTags[0])))],
             tag);
  }
}

void append_tag_bytes(Bytes& out, const char tag[4]) {
  for (int i = 0; i < 4; ++i) {
    out.push_back(static_cast<std::byte>(static_cast<unsigned char>(tag[i])));
  }
}

// 递归生成一棵带预算的随机盒树（生成器自身递归深度有硬上限，与被解析
// 库的迭代栈无关）。
void generate_node(Bytes& out, int depth, int& budget, Rng& rng) {
  const bool want_container = depth < 6 && budget > 0 && rng.chance(55);
  char tag[4];
  pick_tag(rng, want_container, tag);

  Bytes body;
  std::uint32_t extra_header = 0;
  if (want_container) {
    const boxstream::ContainerSpec spec =
        test_resolve_container(boxstream::FourCC::from_bytes(
            reinterpret_cast<const unsigned char*>(tag)),
            nullptr);
    extra_header = spec.extra_header;
    body.insert(body.end(), extra_header, static_cast<std::byte>(0));
    const std::uint32_t child_count = rng.uniform_u32(5);  // 0..4
    for (std::uint32_t i = 0; i < child_count && budget > 0; ++i) {
      generate_node(body, depth + 1, budget, rng);
      --budget;
    }
  } else {
    const std::size_t payload_size = rng.uniform_u32(24);
    body.resize(payload_size);
    for (std::byte& b : body) {
      b = static_cast<std::byte>(rng.next_u64() & 0xFFU);
    }
  }

  const int encoding = static_cast<int>(rng.uniform_u32(10));
  if (encoding < 4) {
    append_u32_be(out, static_cast<std::uint32_t>(8 + body.size()));
    append_tag_bytes(out, tag);
    out.insert(out.end(), body.begin(), body.end());
  } else if (encoding == 4) {
    append_u32_be(out, 0);
    append_tag_bytes(out, tag);
    out.insert(out.end(), body.begin(), body.end());
  } else if (encoding == 5) {
    append_u32_be(out, 1);
    append_tag_bytes(out, tag);
    append_u64_be(out, 16ULL + body.size());
    out.insert(out.end(), body.begin(), body.end());
  } else if (encoding == 6) {
    append_u32_be(out, 1);
    append_tag_bytes(out, tag);
    append_u64_be(out, random_evil_largesize(rng, body.size()));
    out.insert(out.end(), body.begin(), body.end());
  } else {
    append_u32_be(out, random_size_field(rng));
    append_tag_bytes(out, tag);
    out.insert(out.end(), body.begin(), body.end());
  }
}

Bytes generate_tree(Rng& rng) {
  Bytes blob;
  int budget = static_cast<int>(rng.uniform_u32(50)) + 10;  // 10..59 节点预算
  generate_node(blob, 0, budget, rng);
  return blob;
}

Bytes generate_chain(Rng& rng) {
  Bytes current = make_leaf("leaf", rng.uniform_u32(8));
  const int levels = static_cast<int>(rng.uniform_u32(48)) + 1;  // 1..48
  for (int level = 0; level < levels; ++level) {
    if (rng.chance(20)) {
      Bytes wrapped;
      Bytes header = raw_header(random_size_field(rng), "cntr");
      wrapped.reserve(header.size() + current.size());
      wrapped.insert(wrapped.end(), header.begin(), header.end());
      wrapped.insert(wrapped.end(), current.begin(), current.end());
      current.swap(wrapped);
    } else {
      current = make_container("cntr", {current});
    }
  }
  return current;
}

void mutate(Bytes& blob, Rng& rng) {
  if (blob.empty()) return;
  if (rng.chance(55)) {
    blob.resize(rng.uniform_u32(static_cast<std::uint32_t>(blob.size()) + 1U));
  }
  if (blob.empty()) return;
  if (rng.chance(60)) {
    const std::uint32_t flips = rng.uniform_u32(5) + 1;
    for (std::uint32_t i = 0; i < flips; ++i) {
      const std::size_t pos = rng.uniform_u32(
          static_cast<std::uint32_t>(blob.size()));
      blob[pos] = static_cast<std::byte>(
          static_cast<unsigned char>(blob[pos]) ^ (rng.next_u64() & 0xFFU));
    }
  }
  if (rng.chance(25)) {
    const std::size_t pos = rng.uniform_u32(
        static_cast<std::uint32_t>(blob.size() + 1U));
    const std::uint32_t inserts = rng.uniform_u32(8) + 1;
    blob.insert(blob.begin() + static_cast<std::ptrdiff_t>(pos), inserts,
                 static_cast<std::byte>(rng.next_u64() & 0xFFU));
  }
  if (rng.chance(20)) {
    const std::uint32_t prefix = rng.uniform_u32(16);
    Bytes with_prefix;
    with_prefix.reserve(prefix + blob.size());
    for (std::uint32_t i = 0; i < prefix; ++i) {
      with_prefix.push_back(static_cast<std::byte>(rng.next_u64() & 0xFFU));
    }
    with_prefix.insert(with_prefix.end(), blob.begin(), blob.end());
    blob.swap(with_prefix);
  }
}

std::vector<std::span<const std::byte>> make_chunks(const Bytes& blob,
                                                    Rng& rng) {
  const std::uint32_t mode = rng.uniform_u32(4);
  if (mode == 0 || blob.empty()) {
    return std::vector<std::span<const std::byte>>{
        std::span<const std::byte>(blob.data(), blob.size())};
  }
  if (mode == 1) {
    return split_fixed(blob, static_cast<std::size_t>(rng.uniform_u32(16)) + 1);
  }
  if (mode == 2) {
    return split_fixed(blob, 1);
  }
  std::vector<std::span<const std::byte>> chunks;
  std::size_t offset = 0;
  while (offset < blob.size()) {
    const std::size_t step =
        static_cast<std::size_t>(rng.uniform_u32(20)) + 1;
    const std::size_t len = std::min(step, blob.size() - offset);
    chunks.emplace_back(blob.data() + offset, len);
    offset += len;
  }
  return chunks;
}

struct RegressionObserver final : public boxstream::IBoxObserver {
  bool on_box_enter(const boxstream::BoxInfo&) noexcept override {
    ++enters;
    return true;
  }
  void on_box_exit(const boxstream::BoxInfo&) noexcept override { ++exits; }
  std::uint64_t enters = 0;
  std::uint64_t exits = 0;
};

struct Stats {
  std::uint64_t iterations = 0;
  std::uint64_t completed = 0;
  std::uint64_t rejected = 0;
  std::uint64_t checks = 0;
  std::uint64_t failures = 0;
  std::uint64_t total_ns = 0;
  std::uint64_t max_ns = 0;
  std::array<std::uint64_t, 16> code_hist{};
};

void reg_check(Stats& stats, bool cond, std::uint64_t iteration,
               std::uint64_t seed, const char* what) {
  ++stats.checks;
  if (!cond) {
    ++stats.failures;
    if (stats.failures <= 10) {
      std::fprintf(stderr,
                   "  invariant violation at iteration %llu seed %llu: %s\n",
                   static_cast<unsigned long long>(iteration),
                   static_cast<unsigned long long>(seed), what);
    }
  }
}

boxstream::Limits random_limits(Rng& rng) {
  boxstream::Limits limits;
  limits.max_depth = rng.uniform_u32(12) + 1;
  limits.max_box_count = rng.uniform_u32(199) + 1;
  limits.max_total_bytes = 64 + rng.uniform_u32(8192 - 64);
  limits.max_box_declared_size = 16 + rng.uniform_u32(4096 - 16);
  limits.max_total_declared_bytes =
      std::max(limits.max_box_declared_size,
               static_cast<std::uint64_t>(64 + rng.uniform_u32(16384)));
  limits.zero_size_extends_to_boundary = (rng.next_u64() & 1U) != 0;
  return limits;
}

int run(std::uint64_t iterations, std::uint64_t seed) {
  Rng rng(seed);
  Stats stats;

  const auto wall_start = std::chrono::steady_clock::now();
  for (std::uint64_t i = 0; i < iterations; ++i) {
    Rng case_rng(seed ^ (i + 1ULL) * 0x9E3779B97F4A7C15ULL);
    Bytes blob = case_rng.chance(20) ? generate_chain(case_rng)
                                     : generate_tree(case_rng);
    mutate(blob, case_rng);
    auto chunks = make_chunks(blob, case_rng);
    boxstream::Limits limits = random_limits(case_rng);

    RegressionObserver observer;
    boxstream::ParseOptions options;
    options.limits = limits;
    options.resolve_container = &test_resolve_container;
    options.observer = &observer;

    const auto t0 = std::chrono::steady_clock::now();
    boxstream::ParseReport report = boxstream::parse_chunks(chunks, options);
    const auto t1 = std::chrono::steady_clock::now();
    const std::uint64_t ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

    ++stats.iterations;
    stats.total_ns += ns;
    stats.max_ns = std::max(stats.max_ns, ns);
    const int code_index = static_cast<int>(report.error.code);
    if (code_index < static_cast<int>(stats.code_hist.size())) {
      ++stats.code_hist[static_cast<std::size_t>(code_index)];
    }

    if (report.ok()) {
      ++stats.completed;
      reg_check(stats, report.completed, i, seed, "ok report not completed");
      reg_check(stats, report.bytes_consumed == blob.size(), i, seed,
                "completed but consumed != blob size");
      reg_check(stats, report.max_depth_reached <= limits.max_depth, i, seed,
                "depth exceeds limit on success");
      reg_check(stats, report.boxes_seen <= limits.max_box_count, i, seed,
                "box count exceeds limit on success");
      reg_check(stats, observer.exits == observer.enters, i, seed,
                "observer exit/enter imbalance on success");
    } else {
      ++stats.rejected;
      reg_check(stats, report.error.code != ErrorCode::Ok, i, seed,
                "failure report has Ok code");
      reg_check(stats, report.error.offset <= blob.size(), i, seed,
                "error offset beyond blob");
    }
    reg_check(stats, observer.enters == report.boxes_seen, i, seed,
              "observer enters != boxes_seen");
    reg_check(stats, observer.exits <= observer.enters, i, seed,
              "observer exits > enters");
    reg_check(stats, report.max_depth_reached <= limits.max_depth, i, seed,
              "max depth accounting exceeds limit");
  }
  const auto wall_end = std::chrono::steady_clock::now();
  const double wall_ms =
      static_cast<double>(
          std::chrono::duration_cast<std::chrono::microseconds>(wall_end -
                                                                 wall_start)
              .count()) /
      1000.0;

  std::printf("random malformed nested regression\n");
  std::printf("  iterations : %llu (seed %llu)\n",
              static_cast<unsigned long long>(stats.iterations),
              static_cast<unsigned long long>(seed));
  std::printf("  completed  : %llu\n",
              static_cast<unsigned long long>(stats.completed));
  std::printf("  rejected  : %llu\n",
              static_cast<unsigned long long>(stats.rejected));
  std::printf("  checks     : %llu, invariant failures: %llu\n",
              static_cast<unsigned long long>(stats.checks),
              static_cast<unsigned long long>(stats.failures));
  std::printf("  wall time  : %.1f ms\n", wall_ms);
  std::printf("  parse time : avg %.1f ns, max %.3f us\n",
              static_cast<double>(stats.total_ns) /
                  static_cast<double>(stats.iterations),
              static_cast<double>(stats.max_ns) / 1000.0);
  std::printf("  error histogram:\n");
  for (int code = 1; code < static_cast<int>(stats.code_hist.size()); ++code) {
    if (stats.code_hist[static_cast<std::size_t>(code)] != 0) {
      std::printf("    %-24s %llu\n", boxstream::to_string(
                                     static_cast<ErrorCode>(code)),
                  static_cast<unsigned long long>(
                      stats.code_hist[static_cast<std::size_t>(code)]));
    }
  }

  return stats.failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  std::uint64_t iterations = 20000;
  std::uint64_t seed = 20261209ULL;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--iterations" && i + 1 < argc) {
      iterations = static_cast<std::uint64_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (arg == "--seed" && i + 1 < argc) {
      seed = static_cast<std::uint64_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (arg == "--help" || arg == "-h") {
      std::printf("usage: %s [--iterations N] [--seed S]\n", argv[0]);
      return 0;
    }
  }
  if (iterations == 0) iterations = 1;
  return run(iterations, seed);
}
