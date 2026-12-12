#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "format.hpp"
#include "metric_downsample/metric_store.hpp"

namespace fs = std::filesystem;
using metric_downsample::Aggregate;
using metric_downsample::MetricStore;
using metric_downsample::StoreConfig;
using metric_downsample::StoreStats;
using metric_downsample::TimeGranularity;

namespace {

struct BenchOptions {
  std::uint64_t points = 10'000'000;
  int threads = 8;
  std::uint64_t raw_segment_bytes = 4ULL * 1024 * 1024;
  fs::path data_dir;
  bool background_archive = true;
  bool enforce_sla = true;
};

std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::uint64_t directory_bytes(const fs::path& directory) {
  std::error_code error;
  if (!fs::exists(directory, error)) return 0;
  std::uint64_t total = 0;
  for (const auto& entry : fs::recursive_directory_iterator(directory, error)) {
    if (error) break;
    if (entry.is_regular_file(error)) {
      total += static_cast<std::uint64_t>(entry.file_size(error));
    }
  }
  return total;
}

std::uint64_t read_proc_kb(const std::string& key) {
  std::ifstream status("/proc/self/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.rfind(key, 0) == 0) {
      const auto colon = line.find(':');
      const std::string number = line.substr(colon + 1);
      return static_cast<std::uint64_t>(std::stoull(number));
    }
  }
  return 0;
}

double percentile(const std::vector<std::uint64_t>& sorted, double ratio) {
  if (sorted.empty()) return 0.0;
  const std::size_t index = static_cast<std::size_t>(
      std::ceil(ratio * static_cast<double>(sorted.size()))) - 1;
  return static_cast<double>(sorted[std::min(index, sorted.size() - 1)]);
}

std::uint64_t expected_modulo_sum(std::uint64_t count,
                                   std::uint64_t modulus) {
  const std::uint64_t blocks = count / modulus;
  const std::uint64_t remainder = count % modulus;
  const std::uint64_t block_sum = modulus * (modulus - 1) / 2;
  return blocks * block_sum + remainder * (remainder - 1) / 2;
}

BenchOptions parse_args(int argc, char** argv) {
  BenchOptions options;
  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    auto next_value = [&]() -> std::string {
      if (i + 1 >= argc) throw std::invalid_argument("missing value for " + argument);
      return argv[++i];
    };
    if (argument == "--points") {
      options.points = std::stoull(next_value());
    } else if (argument == "--threads") {
      options.threads = std::stoi(next_value());
    } else if (argument == "--segment-bytes") {
      options.raw_segment_bytes = std::stoull(next_value());
    } else if (argument == "--dir") {
      options.data_dir = next_value();
    } else if (argument == "--no-background") {
      options.background_archive = false;
    } else if (argument == "--no-sla") {
      options.enforce_sla = false;
    } else {
      throw std::invalid_argument("unknown argument: " + argument);
    }
  }

  if (options.data_dir.empty()) {
    const char* temporary = std::getenv("TMPDIR");
    fs::path base = (temporary != nullptr && *temporary != '\0')
                        ? fs::path(temporary)
                        : fs::current_path();
    options.data_dir = base / ("md-bench-" + std::to_string(::getpid()));
  }
  if (options.threads <= 0) options.threads = 1;
  return options;
}

}  // namespace

int main(int argc, char** argv) {
  BenchOptions options;
  try {
    options = parse_args(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << "argument error: " << error.what() << '\n';
    return 2;
  }

  std::error_code remove_error;
  fs::remove_all(options.data_dir, remove_error);

  StoreConfig config;
  config.data_dir = options.data_dir;
  config.raw_segment_bytes = options.raw_segment_bytes;
  config.background_archive = options.background_archive;
  config.archive_interval = std::chrono::milliseconds(25);

  std::cout << "Starting benchmark: points=" << options.points
            << " threads=" << options.threads
            << " dir=" << options.data_dir.string() << '\n';

  auto store = MetricStore::open(config);
  const std::int64_t base_ns = 1'699'920'000'000'000'000LL;
  const std::int64_t span_ns =
      static_cast<std::int64_t>(options.points) * 1'000'000LL;

  std::vector<std::vector<std::uint64_t>> latency_samples(
      static_cast<std::size_t>(options.threads));
  const std::uint64_t points_per_thread = options.points / options.threads;

  const std::int64_t write_start = now_ns();
  std::vector<std::thread> writers;
  writers.reserve(static_cast<std::size_t>(options.threads));
  for (int thread = 0; thread < options.threads; ++thread) {
    const std::uint64_t begin =
        static_cast<std::uint64_t>(thread) * points_per_thread;
    const std::uint64_t end =
        (thread == options.threads - 1)
            ? options.points
            : begin + points_per_thread;
    latency_samples[thread].reserve(static_cast<std::size_t>(end - begin));
    writers.emplace_back([&, thread, begin, end] {
      auto& samples = latency_samples[thread];
      for (std::uint64_t index = begin; index < end; ++index) {
        const double value = static_cast<double>(index % 1000);
        const std::int64_t timestamp =
            base_ns + static_cast<std::int64_t>(index) * 1'000'000LL;
        const std::int64_t start = now_ns();
        const bool accepted = store->write("bench.metric", timestamp, value);
        const std::int64_t elapsed = now_ns() - start;
        if (!accepted) {
          std::cerr << "write failed at index " << index << '\n';
        }
        samples.push_back(static_cast<std::uint64_t>(std::max<std::int64_t>(
            0, elapsed)));
      }
    });
  }
  for (std::thread& writer : writers) writer.join();
  const std::int64_t write_elapsed_ns = now_ns() - write_start;

  std::vector<std::uint64_t> all_latencies;
  std::size_t latency_count = 0;
  for (const auto& samples : latency_samples) latency_count += samples.size();
  all_latencies.reserve(latency_count);
  for (auto& samples : latency_samples) {
    all_latencies.insert(all_latencies.end(), samples.begin(), samples.end());
  }
  std::sort(all_latencies.begin(), all_latencies.end());

  store->wait_for_background_archive();
  const std::int64_t archive_start = now_ns();
  store->archive_and_cleanup();
  const std::int64_t archive_elapsed_ns = now_ns() - archive_start;

  const std::int64_t query_start = now_ns();
  const auto hour = store->query("bench.metric", base_ns, base_ns + span_ns,
                                 TimeGranularity::Hour);
  const auto minute = store->query("bench.metric", base_ns, base_ns + span_ns,
                                  TimeGranularity::Minute);
  const std::int64_t query_elapsed_ns = now_ns() - query_start;

  std::uint64_t observed_count = 0;
  double observed_sum = 0.0;
  for (const Aggregate& aggregate : hour) {
    observed_count += aggregate.count;
    observed_sum += aggregate.sum;
  }
  std::uint64_t minute_count = 0;
  for (const Aggregate& aggregate : minute) minute_count += aggregate.count;

  const StoreStats stats = store->stats();
  const std::uint64_t rss_kb = read_proc_kb("VmRSS:");
  const std::uint64_t high_water_kb = read_proc_kb("VmHWM:");
  store->close();

  const std::uint64_t final_bytes = directory_bytes(options.data_dir);
  const std::uint64_t raw_equivalent_bytes =
      options.points * metric_downsample::format::kRawFrameSize;
  const double reduction_ratio =
      1.0 - static_cast<double>(final_bytes) /
                static_cast<double>(raw_equivalent_bytes);
  const double p50_us = percentile(all_latencies, 0.50) / 1'000.0;
  const double p99_us = percentile(all_latencies, 0.99) / 1'000.0;
  const double p999_us = percentile(all_latencies, 0.999) / 1'000.0;
  const double max_us = static_cast<double>(all_latencies.back()) / 1'000.0;
  const double write_seconds =
      static_cast<double>(write_elapsed_ns) / 1'000'000'000.0;
  const double throughput =
      static_cast<double>(options.points) / write_seconds;
  const std::uint64_t expected_sum = expected_modulo_sum(options.points, 1000);

  std::cout << "\n=== Benchmark Result ===\n";
  std::cout << "write_wall_seconds=" << write_seconds << '\n';
  std::cout << "write_throughput_points_per_second=" << throughput << '\n';
  std::cout << "write_latency_p50_us=" << p50_us << '\n';
  std::cout << "write_latency_p99_us=" << p99_us << '\n';
  std::cout << "write_latency_p999_us=" << p999_us << '\n';
  std::cout << "write_latency_max_us=" << max_us << '\n';
  std::cout << "final_archive_seconds="
            << static_cast<double>(archive_elapsed_ns) / 1'000'000'000.0
            << '\n';
  std::cout << "hour_plus_minute_query_ms="
            << static_cast<double>(query_elapsed_ns) / 1'000'000.0 << '\n';
  std::cout << "observed_hour_count=" << observed_count << '\n';
  std::cout << "observed_minute_count=" << minute_count << '\n';
  std::cout << "expected_count=" << options.points << '\n';
  std::cout << "observed_sum=" << static_cast<std::uint64_t>(observed_sum)
            << " expected_sum=" << expected_sum << '\n';
  std::cout << "archive_jobs=" << stats.archive_job_count << '\n';
  std::cout << "rollup_files=" << stats.rollup_file_count << '\n';
  std::cout << "rollup_records=" << stats.rollup_record_count << '\n';
  std::cout << "rollup_bytes_mib="
            << static_cast<double>(stats.rollup_bytes) / (1024.0 * 1024.0)
            << '\n';
  std::cout << "final_disk_bytes_mib="
            << static_cast<double>(final_bytes) / (1024.0 * 1024.0) << '\n';
  std::cout << "raw_equivalent_bytes_mib="
            << static_cast<double>(raw_equivalent_bytes) / (1024.0 * 1024.0)
            << '\n';
  std::cout << "storage_reduction_percent=" << reduction_ratio * 100.0
            << '\n';
  std::cout << "rss_mib=" << static_cast<double>(rss_kb) / 1024.0 << '\n';
  std::cout << "rss_high_water_mib=" <<
      static_cast<double>(high_water_kb) / 1024.0 << '\n';

  bool success = observed_count == options.points &&
                 minute_count == options.points &&
                 static_cast<std::uint64_t>(observed_sum) == expected_sum &&
                 reduction_ratio >= 0.70;
  if (options.enforce_sla) {
    success = success && percentile(all_latencies, 0.99) <= 1'000'000.0;
  }
  std::cout << "verdict=" << (success ? "PASS" : "FAIL") << '\n';
  return success ? 0 : 1;
}
