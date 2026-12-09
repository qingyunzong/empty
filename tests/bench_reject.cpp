// 非法结构拒绝延迟基准：对一批典型伪造载荷重复解析，统计平均/最小耗时，
// 证明拒绝路径是 O(箱头) 的微秒级（Release 下通常为数百纳秒）。

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "box_builder.hpp"

namespace {

using namespace boxtest;
using boxstream::ErrorCode;

struct Case {
  const char* name;
  Bytes blob;
  ErrorCode expected;
  bool use_test_resolver;
};

boxstream::ParseOptions make_options(bool test_resolver) {
  boxstream::ParseOptions options;
  if (test_resolver) {
    options.resolve_container = &test_resolve_container;
  }
  return options;
}

}  // namespace

int main() {
  std::vector<Case> cases;

  {
    Bytes child = make_large_box("evil", UINT64_MAX - 7U);
    cases.push_back({"largesize wrap (pos+len overflow)",
                     make_container("cntr", {child}),
                     ErrorCode::IntegerOverflow, true});
  }
  {
    Bytes child = make_large_box("evil", UINT64_MAX);
    cases.push_back({"largesize = UINT64_MAX",
                     make_container("cntr", {child}),
                     ErrorCode::IntegerOverflow, true});
  }
  cases.push_back({"u32 size with high bit",
                  make_raw_box(0x80000000U, "big!", {}),
                  ErrorCode::BoxExceedsParent, false});
  cases.push_back({"u32 size 0xFFFFFFF0",
                  make_raw_box(0xFFFFFFF0U, "neg!", {}),
                  ErrorCode::BoxExceedsParent, false});
  cases.push_back({"size < header (4)",
                  make_raw_box(4U, "tiny", {}),
                  ErrorCode::InvalidBoxSize, false});
  cases.push_back({"largesize < 16",
                  make_large_box("lg1", 15),
                  ErrorCode::InvalidBoxSize, false});
  {
    Bytes over_child = make_raw_box(100U, "chld", {});
    cases.push_back({"child exceeds parent",
                     make_container("cntr", {over_child}),
                     ErrorCode::BoxExceedsParent, true});
  }
  cases.push_back({"truncated 3-byte header", Bytes(3, std::byte{0}),
                  ErrorCode::TruncatedHeader, false});
  cases.push_back({"large header truncated",
                  make_raw_box(1U, "lgx", {}),
                  ErrorCode::TruncatedHeader, false});
  {
    Bytes stream = concat({make_leaf("free", 4),
                           Bytes(3, std::byte{0})});
    cases.push_back({"trailing partial header", stream,
                     ErrorCode::TruncatedHeader, false});
  }
  // 深度超限链（12 层 cntr，限额 4）。
  {
    Bytes chain = make_leaf("leaf", 0);
    for (int i = 0; i < 12; ++i) {
      chain = make_container("cntr", {chain});
    }
    boxstream::Limits depth_limits;
    depth_limits.max_depth = 4;
    // 该用例使用自定义限额，单独计时。
    boxstream::ParseOptions options;
    options.limits = depth_limits;
    options.resolve_container = &test_resolve_container;
    boxstream::ParseReport probe = boxstream::parse_buffer(chain, options);
    if (probe.error.code != ErrorCode::DepthLimit) {
      std::fprintf(stderr, "depth case setup failed: %s\n",
                   boxstream::to_string(probe.error.code));
      return 1;
    }
    constexpr int kRounds = 20000;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kRounds; ++i) {
      boxstream::ParseReport r = boxstream::parse_buffer(chain, options);
      if (r.error.code != ErrorCode::DepthLimit) {
        std::fprintf(stderr, "depth case mismatch on round %d\n", i);
        return 1;
      }
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double avg_ns =
        static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                .count()) /
        static_cast<double>(kRounds);
    std::printf("case %-32s avg %8.1f ns\n", "depth-limit chain", avg_ns);
  }

  constexpr int kRounds = 20000;
  int failures = 0;
  double worst_avg_ns = 0.0;

  for (const Case& test_case : cases) {
    boxstream::ParseOptions options = make_options(test_case.use_test_resolver);
    boxstream::ParseReport probe =
        boxstream::parse_buffer(test_case.blob, options);
    if (probe.error.code != test_case.expected) {
      std::fprintf(stderr, "case '%s' expected %s got %s (offset %llu)\n",
                   test_case.name,
                   boxstream::to_string(test_case.expected),
                   boxstream::to_string(probe.error.code),
                   static_cast<unsigned long long>(probe.error.offset));
      ++failures;
      continue;
    }

    std::uint64_t min_ns = UINT64_MAX;
    const auto start = std::chrono::steady_clock::now();
    for (int round = 0; round < kRounds; ++round) {
      const auto a = std::chrono::steady_clock::now();
      boxstream::ParseReport report =
          boxstream::parse_buffer(test_case.blob, options);
      const auto b = std::chrono::steady_clock::now();
      const auto ns = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
      min_ns = std::min(min_ns, ns);
      if (report.error.code != test_case.expected) {
        std::fprintf(stderr, "case '%s' mismatched on round %d\n",
                     test_case.name, round);
        ++failures;
        break;
      }
    }
    const auto end = std::chrono::steady_clock::now();
    const double avg_ns =
        static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - start)
                .count()) /
        static_cast<double>(kRounds);
    worst_avg_ns = std::max(worst_avg_ns, avg_ns);
    std::printf("case %-32s avg %8.1f ns  min %6llu ns\n", test_case.name,
                avg_ns, static_cast<unsigned long long>(min_ns));
  }

#if defined(__SANITIZE_ADDRESS__)
  constexpr double kMaxAvgNs = 100000.0;  // 消毒编译下放宽到 100us
  std::printf("sanitizer build detected; threshold %.0f ns\n", kMaxAvgNs);
#else
  constexpr double kMaxAvgNs = 5000.0;    // Release 下要求亚 5us
  std::printf("release build; threshold %.0f ns\n", kMaxAvgNs);
#endif

  std::printf("worst average rejection latency: %.1f ns (%.3f us)\n",
              worst_avg_ns, worst_avg_ns / 1000.0);
  if (worst_avg_ns > kMaxAvgNs) {
    std::fprintf(stderr, "performance threshold exceeded\n");
    ++failures;
  }

  std::printf("benchmark %s (%d failures)\n", failures == 0 ? "PASS" : "FAIL",
              failures);
  return failures == 0 ? 0 : 1;
}
