#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "metric_downsample/metric_store.hpp"

namespace fs = std::filesystem;
using metric_downsample::Aggregate;
using metric_downsample::MetricStore;
using metric_downsample::StoreConfig;
using metric_downsample::StoreStats;
using metric_downsample::TimeGranularity;

namespace {

struct TempDirectory {
  fs::path path;
  bool keep = false;

  explicit TempDirectory(const std::string& prefix) {
    const char* temporary = std::getenv("TMPDIR");
    fs::path base = (temporary != nullptr && *temporary != '\0')
                        ? fs::path(temporary)
                        : fs::current_path();
    std::string pattern = (base / (prefix + "-XXXXXX")).string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    if (::mkdtemp(buffer.data()) == nullptr) {
      throw std::runtime_error("mkdtemp failed for " + pattern);
    }
    path = fs::path(buffer.data());
    keep = std::getenv("MD_KEEP_TMP") != nullptr;
  }

  ~TempDirectory() {
    if (!keep) {
      std::error_code error;
      fs::remove_all(path, error);
    }
  }
};

#define CHECK(condition)                                                     \
  do {                                                                       \
    if (!(condition)) {                                                      \
      std::cerr << "CHECK failed: " #condition << " at " << __FILE__ << ":"  \
                << __LINE__ << '\n';                                         \
      return 1;                                                              \
    }                                                                        \
  } while (false)

#define CHECK_NEAR(actual, expected, tolerance)                             \
  do {                                                                       \
    const double actual_value = static_cast<double>(actual);                 \
    const double expected_value = static_cast<double>(expected);             \
    const double scale = std::max(1.0, std::abs(expected_value));             \
    if (std::abs(actual_value - expected_value) >                           \
        static_cast<double>(tolerance) * scale) {                            \
      std::cerr << "CHECK_NEAR failed: " #actual "=" << actual_value         \
                << " " #expected "=" << expected_value << " at " << __FILE__ \
                << ":" << __LINE__ << '\n';                                  \
      return 1;                                                              \
    }                                                                        \
  } while (false)

constexpr std::int64_t kAlignedBaseNs = 1'699'920'000'000'000'000LL;

std::uint64_t total_count(const std::vector<Aggregate>& values) {
  std::uint64_t result = 0;
  for (const Aggregate& value : values) result += value.count;
  return result;
}

double total_sum(const std::vector<Aggregate>& values) {
  double result = 0.0;
  for (const Aggregate& value : values) result += value.sum;
  return result;
}

double expected_modulo_sum(std::int64_t count, int modulus) {
  double result = 0.0;
  for (std::int64_t i = 0; i < count; ++i) {
    result += static_cast<double>((i * 7) % modulus);
  }
  return result;
}

int assert_aggregates_equal(const std::vector<Aggregate>& expected,
                            const std::vector<Aggregate>& actual) {
  CHECK(actual.size() == expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    CHECK(actual[i].metric == expected[i].metric);
    CHECK(actual[i].bucket_start_ns == expected[i].bucket_start_ns);
    CHECK(actual[i].bucket_end_ns == expected[i].bucket_end_ns);
    CHECK(actual[i].count == expected[i].count);
    CHECK(actual[i].min == expected[i].min);
    CHECK(actual[i].max == expected[i].max);
    CHECK(actual[i].last == expected[i].last);
    CHECK(actual[i].last_timestamp_ns == expected[i].last_timestamp_ns);
    CHECK_NEAR(actual[i].sum, expected[i].sum, 1e-12);
  }
  return 0;
}

int test_multi_granularity_archive_restart() {
  TempDirectory directory("md-basic");
  StoreConfig config;
  config.data_dir = directory.path;
  config.background_archive = false;
  config.raw_segment_bytes = 128 * 1024;

  constexpr std::int64_t point_count = 120'000;
  constexpr std::int64_t step_ns = 100'000'000LL;
  const std::int64_t end_ns = kAlignedBaseNs + point_count * step_ns;

  {
    auto store = MetricStore::open(config);
    for (std::int64_t i = 0; i < point_count; ++i) {
      const double value = static_cast<double>((i * 7) % 13);
      CHECK(store->write("cpu.usage", kAlignedBaseNs + i * step_ns, value));
    }
    CHECK(store->stats().write_count == static_cast<std::uint64_t>(point_count));
    CHECK(store->stats().write_failure_count == 0);

    const auto raw_second = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Second);
    const auto raw_minute = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Minute);
    const auto raw_five = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::FiveMinutes);
    const auto raw_hour = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Hour);

    CHECK(total_count(raw_second) == static_cast<std::uint64_t>(point_count));
    CHECK(total_count(raw_minute) == static_cast<std::uint64_t>(point_count));
    CHECK(total_count(raw_five) == static_cast<std::uint64_t>(point_count));
    CHECK(total_count(raw_hour) == static_cast<std::uint64_t>(point_count));
    CHECK_NEAR(total_sum(raw_hour), expected_modulo_sum(point_count, 13),
               1e-12);
    CHECK(raw_hour.size() == 4);

    store->archive_and_cleanup();
    const StoreStats archived_stats = store->stats();
    CHECK(archived_stats.archived_point_count ==
          static_cast<std::uint64_t>(point_count));
    CHECK(archived_stats.write_failure_count == 0);
    CHECK(archived_stats.live_raw_bytes == 0);
    CHECK(archived_stats.raw_points_in_live_segments == 0);
    CHECK(archived_stats.rollup_record_count > 0);

    const auto rolled_second = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Second);
    const auto rolled_minute = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Minute);
    const auto rolled_five = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::FiveMinutes);
    const auto rolled_hour = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Hour);

    if (assert_aggregates_equal(raw_second, rolled_second) != 0) return 1;
    if (assert_aggregates_equal(raw_minute, rolled_minute) != 0) return 1;
    if (assert_aggregates_equal(raw_five, rolled_five) != 0) return 1;
    if (assert_aggregates_equal(raw_hour, rolled_hour) != 0) return 1;

    store->archive_and_cleanup();
    const auto idempotent_hour = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Hour);
    CHECK(total_count(idempotent_hour) ==
          static_cast<std::uint64_t>(point_count));
    if (assert_aggregates_equal(rolled_hour, idempotent_hour) != 0) return 1;

    store->close();
  }

  {
    auto store = MetricStore::open(config);
    const auto restarted_hour = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Hour);
    const auto restarted_minute = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Minute);
    CHECK(total_count(restarted_hour) ==
          static_cast<std::uint64_t>(point_count));
    CHECK(total_count(restarted_minute) ==
          static_cast<std::uint64_t>(point_count));
    CHECK_NEAR(total_sum(restarted_hour),
               expected_modulo_sum(point_count, 13), 1e-12);
    store->archive_and_cleanup();
    const auto after_restart_archive = store->query(
        "cpu.usage", kAlignedBaseNs, end_ns, TimeGranularity::Hour);
    CHECK(total_count(after_restart_archive) ==
          static_cast<std::uint64_t>(point_count));
    store->close();
  }

  return 0;
}

int test_concurrent_writers_with_background_archive() {
  TempDirectory directory("md-concurrent");
  StoreConfig config;
  config.data_dir = directory.path;
  config.background_archive = true;
  config.archive_interval = std::chrono::milliseconds(10);
  config.raw_segment_bytes = 256 * 1024;

  constexpr int thread_count = 8;
  constexpr std::int64_t points_per_thread = 20'000;
  constexpr std::int64_t total_points = thread_count * points_per_thread;
  constexpr std::int64_t step_ns = 1'000'000LL;
  const std::int64_t end_ns = kAlignedBaseNs + total_points * step_ns;

  auto store = MetricStore::open(config);
  std::vector<std::thread> writers;
  writers.reserve(thread_count);
  for (int thread = 0; thread < thread_count; ++thread) {
    writers.emplace_back([&, thread] {
      for (std::int64_t local = 0; local < points_per_thread; ++local) {
        const std::int64_t global =
            static_cast<std::int64_t>(thread) * points_per_thread + local;
        const double value = static_cast<double>(global % 1000);
        if (!store->write("cpu.multi", kAlignedBaseNs + global * step_ns,
                          value)) {
          std::cerr << "concurrent write failed at " << global << '\n';
        }
      }
    });
  }
  for (std::thread& writer : writers) writer.join();

  CHECK(store->stats().write_count == static_cast<std::uint64_t>(total_points));
  CHECK(store->stats().write_failure_count == 0);
  store->wait_for_background_archive();
  store->archive_and_cleanup();

  const auto hour = store->query("cpu.multi", kAlignedBaseNs, end_ns,
                                  TimeGranularity::Hour);
  const auto minute = store->query("cpu.multi", kAlignedBaseNs, end_ns,
                                   TimeGranularity::Minute);
  CHECK(total_count(hour) == static_cast<std::uint64_t>(total_points));
  CHECK(total_count(minute) == static_cast<std::uint64_t>(total_points));
  CHECK_NEAR(total_sum(hour), expected_modulo_sum(total_points, 1000),
             1e-10);

  store->close();

  auto reopened = MetricStore::open(config);
  const auto restarted = reopened->query("cpu.multi", kAlignedBaseNs, end_ns,
                                        TimeGranularity::Hour);
  CHECK(total_count(restarted) == static_cast<std::uint64_t>(total_points));
  CHECK_NEAR(total_sum(restarted), expected_modulo_sum(total_points, 1000),
             1e-10);
  reopened->close();
  return 0;
}

int test_unknown_metric_and_empty_range() {
  TempDirectory directory("md-empty");
  StoreConfig config;
  config.data_dir = directory.path;
  config.background_archive = false;
  auto store = MetricStore::open(config);
  CHECK(store->query("missing", 0, 100, TimeGranularity::Second).empty());
  CHECK(store->query("cpu", 100, 100, TimeGranularity::Second).empty());
  CHECK(store->write("cpu", 1'000'000'000LL, 1.5));
  const auto result = store->query("cpu", 0, 2'000'000'000LL, 1'000'000'000LL);
  CHECK(result.size() == 1);
  CHECK(result[0].count == 1);
  CHECK(result[0].sum == 1.5);
  CHECK(result[0].min == 1.5);
  CHECK(result[0].max == 1.5);
  CHECK(result[0].last == 1.5);
  store->close();
  return 0;
}

}  // namespace

int main() {
  int result = 0;
  result |= test_multi_granularity_archive_restart();
  result |= test_concurrent_writers_with_background_archive();
  result |= test_unknown_metric_and_empty_range();
  if (result == 0) {
    std::cout << "all metric store tests passed\n";
  }
  return result;
}
