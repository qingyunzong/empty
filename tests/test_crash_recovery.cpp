#include <sys/wait.h>
#include <unistd.h>

#include <cmath>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "metric_downsample/metric_store.hpp"

namespace fs = std::filesystem;
using metric_downsample::MetricStore;
using metric_downsample::StoreConfig;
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
constexpr std::int64_t kPointCount = 30'000;

double expected_sum() {
  double result = 0.0;
  for (std::int64_t i = 0; i < kPointCount; ++i) {
    result += static_cast<double>(i % 97);
  }
  return result;
}

int verify_store(const fs::path& directory, const std::string& label) {
  StoreConfig config;
  config.data_dir = directory;
  config.background_archive = false;
  config.raw_segment_bytes = 32 * 1024;

  auto store = MetricStore::open(config);
  const std::int64_t end_ns = kBaseNs + kPointCount * 1'000'000LL;
  auto hour = store->query("crash.metric", kBaseNs, end_ns,
                           TimeGranularity::Hour);
  std::uint64_t count = 0;
  double sum = 0.0;
  for (const auto& aggregate : hour) {
    count += aggregate.count;
    sum += aggregate.sum;
  }
  if (count != static_cast<std::uint64_t>(kPointCount)) {
    std::cerr << label << ": expected count " << kPointCount << " got "
              << count << '\n';
    return 1;
  }
  if (std::abs(sum - expected_sum()) > 1e-9 * expected_sum()) {
    std::cerr << label << ": sum mismatch " << sum << " expected "
              << expected_sum() << '\n';
    return 1;
  }

  store->archive_and_cleanup();
  auto after_archive = store->query("crash.metric", kBaseNs, end_ns,
                                    TimeGranularity::Hour);
  std::uint64_t after_count = 0;
  for (const auto& aggregate : after_archive) {
    after_count += aggregate.count;
  }
  if (after_count != static_cast<std::uint64_t>(kPointCount)) {
    std::cerr << label << ": post-recovery archive duplicated/lost count "
              << after_count << '\n';
    return 1;
  }
  store->close();

  auto reopened = MetricStore::open(config);
  auto restarted = reopened->query("crash.metric", kBaseNs, end_ns,
                                  TimeGranularity::Hour);
  std::uint64_t restarted_count = 0;
  for (const auto& aggregate : restarted) {
    restarted_count += aggregate.count;
  }
  if (restarted_count != static_cast<std::uint64_t>(kPointCount)) {
    std::cerr << label << ": reopen count mismatch " << restarted_count
              << '\n';
    return 1;
  }
  reopened->close();
  return 0;
}

int run_crash_window(const char* crash_point) {
  TempDirectory directory("md-crash");
  pid_t child = ::fork();
  if (child < 0) {
    std::cerr << "fork failed: " << std::strerror(errno) << '\n';
    return 1;
  }

  if (child == 0) {
    try {
      ::setenv("MD_CRASH_POINT", crash_point, 1);
      StoreConfig config;
      config.data_dir = directory.path;
      config.background_archive = false;
      config.raw_segment_bytes = 32 * 1024;
      auto store = MetricStore::open(config);
      for (std::int64_t i = 0; i < kPointCount; ++i) {
        const double value = static_cast<double>(i % 97);
        if (!store->write("crash.metric", kBaseNs + i * 1'000'000LL,
                          value)) {
          ::_exit(3);
        }
      }
      store->archive_and_cleanup();
      ::_exit(0);
    } catch (...) {
      ::_exit(2);
    }
  }

  int status = 0;
  if (::waitpid(child, &status, 0) < 0) {
    std::cerr << "waitpid failed\n";
    return 1;
  }
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
    std::cerr << crash_point
              << ": child did not die from SIGKILL; status=" << status
              << '\n';
    return 1;
  }

  std::cout << "crash window " << crash_point << " recovered\n";
  return verify_store(directory.path, crash_point);
}

}  // namespace

int main() {
  const char* points[] = {
      "after_rollup_write",
      "after_rollup_rename",
      "after_commit",
  };
  for (const char* point : points) {
    if (run_crash_window(point) != 0) {
      std::cerr << "crash recovery test failed at " << point << '\n';
      return 1;
    }
  }
  std::cout << "all crash recovery tests passed\n";
  return 0;
}
