#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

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
  explicit TempDirectory(const std::string& prefix) {
    const char* temporary = std::getenv("TMPDIR");
    fs::path base = (temporary != nullptr && *temporary != '\0')
                        ? fs::path(temporary)
                        : fs::current_path();
    std::string pattern = (base / (prefix + "-XXXXXX")).string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    if (::mkdtemp(buffer.data()) == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    path = fs::path(buffer.data());
  }

  ~TempDirectory() {
    std::error_code error;
    fs::remove_all(path, error);
  }
};

constexpr std::int64_t kBaseNs = 1'699'920'000'000'000'000LL;
constexpr std::int64_t kQueryEndNs =
    kBaseNs + 24LL * 60 * 60 * 1'000'000'000LL;

void run_writer_child(const fs::path& directory) {
  StoreConfig config;
  config.data_dir = directory;
  config.background_archive = true;
  config.archive_interval = std::chrono::milliseconds(10);
  config.raw_segment_bytes = 64 * 1024;

  auto store = MetricStore::open(config);
  std::atomic<std::uint64_t> next_index{0};
  std::vector<std::thread> writers;
  for (int thread = 0; thread < 4; ++thread) {
    writers.emplace_back([&] {
      while (true) {
        const std::uint64_t index =
            next_index.fetch_add(1, std::memory_order_relaxed);
        const std::int64_t timestamp =
            kBaseNs + static_cast<std::int64_t>(index) * 1'000'000LL;
        store->write("stress.metric", timestamp,
                     static_cast<double>(index % 1000));
      }
    });
  }

  while (true) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
}

std::uint64_t query_hour_count(const fs::path& directory) {
  StoreConfig config;
  config.data_dir = directory;
  config.background_archive = false;
  auto store = MetricStore::open(config);
  const auto hours =
      store->query("stress.metric", kBaseNs, kQueryEndNs,
                   TimeGranularity::Hour);
  std::uint64_t count = 0;
  for (const Aggregate& aggregate : hours) count += aggregate.count;
  store->close();
  return count;
}

int verify_recovery(const fs::path& directory, int iteration) {
  StoreConfig config;
  config.data_dir = directory;
  config.background_archive = false;

  std::uint64_t first_count = 0;
  std::uint64_t archived_count = 0;
  {
    auto store = MetricStore::open(config);
    store->archive_and_cleanup();
    const StoreStats stats = store->stats();
    archived_count = stats.archived_point_count;

    const auto hours =
        store->query("stress.metric", kBaseNs, kQueryEndNs,
                     TimeGranularity::Hour);
    for (const Aggregate& aggregate : hours) first_count += aggregate.count;
    store->close();
  }

  if (first_count == 0) {
    std::cerr << "stress iteration " << iteration << ": no recovered points\n";
    return 1;
  }
  if (first_count != archived_count) {
    std::cerr << "stress iteration " << iteration
              << ": query count=" << first_count
              << " archived count=" << archived_count << '\n';
    return 1;
  }

  const std::uint64_t reopened_count = query_hour_count(directory);
  if (reopened_count != first_count) {
    std::cerr << "stress iteration " << iteration
              << ": reopen count changed " << first_count << " -> "
              << reopened_count << '\n';
    return 1;
  }

  {
    auto store = MetricStore::open(config);
    store->archive_and_cleanup();
    const auto hours =
        store->query("stress.metric", kBaseNs, kQueryEndNs,
                     TimeGranularity::Hour);
    std::uint64_t final_count = 0;
    for (const Aggregate& aggregate : hours) final_count += aggregate.count;
    store->close();
    if (final_count != first_count) {
      std::cerr << "stress iteration " << iteration
                << ": second archive changed count " << first_count << " -> "
                << final_count << '\n';
      return 1;
    }
  }

  std::cout << "stress iteration " << iteration << " recovered "
            << first_count << " unique points without duplication\n";
  return 0;
}

int run_iteration(int iteration, std::chrono::milliseconds kill_delay) {
  TempDirectory directory("md-stress");
  const pid_t child = ::fork();
  if (child < 0) {
    std::cerr << "fork failed\n";
    return 1;
  }

  if (child == 0) {
    try {
      run_writer_child(directory.path);
    } catch (...) {
      ::_exit(2);
    }
    ::_exit(0);
  }

  std::this_thread::sleep_for(kill_delay);
  if (::kill(child, SIGKILL) != 0) {
    std::cerr << "kill failed: " << std::strerror(errno) << '\n';
    return 1;
  }

  int status = 0;
  if (::waitpid(child, &status, 0) < 0) {
    std::cerr << "waitpid failed\n";
    return 1;
  }
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
    std::cerr << "stress child was not killed by SIGKILL\n";
    return 1;
  }

  return verify_recovery(directory.path, iteration);
}

}  // namespace

int main() {
  for (int iteration = 0; iteration < 3; ++iteration) {
    const auto delay = std::chrono::milliseconds(250 + iteration * 250);
    if (run_iteration(iteration, delay) != 0) return 1;
  }
  std::cout << "all crash stress tests passed\n";
  return 0;
}
