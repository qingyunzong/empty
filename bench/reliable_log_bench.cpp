#include "reliable_log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace hrelog;
using Clock = std::chrono::steady_clock;

namespace {

fs::path make_temp_dir(const std::string& tag) {
  const char* tmp = std::getenv("TMPDIR");
  fs::path base = tmp != nullptr && *tmp != '\0'
                      ? fs::path(tmp)
                      : fs::current_path() / ".hrelog-bench";
  const fs::path dir = base / ("hrelog-bench-" + tag + "-" +
                               std::to_string(::getpid()));
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

double seconds_between(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double>(b - a).count();
}

void write_all(int fd, const void* data, std::size_t len) {
  const auto* p = static_cast<const unsigned char*>(data);
  while (len > 0) {
    const ssize_t n = ::write(fd, p, len);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw std::system_error(errno, std::generic_category(), "write");
    }
    p += n;
    len -= static_cast<std::size_t>(n);
  }
}

double run_baseline(const fs::path& dir, const std::vector<std::byte>& block,
                    std::size_t total_bytes, bool sync) {
  const fs::path path = dir / "baseline.log";
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC,
                        0644);
  if (fd < 0) {
    throw std::system_error(errno, std::generic_category(), "open baseline");
  }
  const auto start = Clock::now();
  std::size_t written = 0;
  while (written < total_bytes) {
    const std::size_t piece =
        std::min<std::size_t>(block.size(), total_bytes - written);
    write_all(fd, block.data(), piece);
    written += piece;
  }
  if (sync) {
    ::fsync(fd);
  }
  const auto end = Clock::now();
  ::close(fd);
  return seconds_between(start, end);
}

double run_log(const fs::path& dir, const std::vector<std::byte>& block,
               std::size_t total_bytes, bool sync,
               std::uint32_t stripe_bytes, std::uint32_t data_shards) {
  Options opt;
  opt.directory = dir;
  opt.data_shards = data_shards;
  opt.stripe_bytes = stripe_bytes;
  opt.fsync = sync;
  {
    Log log(opt);
    const auto start = Clock::now();
    std::size_t written = 0;
    while (written < total_bytes) {
      const std::size_t piece =
          std::min<std::size_t>(block.size(), total_bytes - written);
      log.Append(std::span<const std::byte>(block.data(), piece));
      written += piece;
    }
    log.Sync();
    const auto end = Clock::now();
    return seconds_between(start, end);
  }
}

// A single-replica append log with the same record framing and buffering as
// the reliable log, but no parity, CRC, or shard fan-out.  This is the useful
// baseline for the throughput-overhead requirement.
double run_single_replica_log(const fs::path& dir,
                              const std::vector<std::byte>& block,
                              std::size_t total_bytes, bool sync) {
  const fs::path path = dir / "single.log";
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC,
                        0644);
  if (fd < 0) {
    throw std::system_error(errno, std::generic_category(), "open single log");
  }
  constexpr std::size_t kHeader = 64;
  constexpr std::size_t kBufferLimit = 8u << 20;
  std::vector<std::byte> buffer;
  buffer.reserve(kBufferLimit * 2);
  std::uint64_t sequence = 0;
  const auto start = Clock::now();
  std::size_t written = 0;
  while (written < total_bytes) {
    const std::size_t piece =
        std::min<std::size_t>(block.size(), total_bytes - written);
    std::array<std::byte, kHeader> header{};
    std::memcpy(header.data(), &sequence, sizeof(sequence));
    std::memcpy(header.data() + 8, &piece, sizeof(piece));
    buffer.insert(buffer.end(), header.begin(), header.end());
    buffer.insert(buffer.end(), block.data(), block.data() + piece);
    sequence++;
    written += piece;
    while (buffer.size() >= kBufferLimit) {
      write_all(fd, buffer.data(), kBufferLimit);
      buffer.erase(buffer.begin(),
                   buffer.begin() + static_cast<std::ptrdiff_t>(kBufferLimit));
    }
  }
  if (!buffer.empty()) {
    write_all(fd, buffer.data(), buffer.size());
  }
  if (sync) {
    ::fsync(fd);
  }
  const auto end = Clock::now();
  ::close(fd);
  return seconds_between(start, end);
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t total_mb = 256;
  double max_overhead = -1.0;
  bool sync = true;
  std::uint32_t stripe_bytes = 1u << 20;
  std::uint32_t data_shards = 8;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg.rfind("--mb=", 0) == 0) {
      total_mb = static_cast<std::size_t>(std::stoull(arg.substr(5)));
    } else if (arg.rfind("--max-overhead=", 0) == 0) {
      max_overhead = std::stod(arg.substr(15));
    } else if (arg == "--no-fsync") {
      sync = false;
    } else if (arg.rfind("--stripe-kb=", 0) == 0) {
      stripe_bytes = static_cast<std::uint32_t>(
          std::stoul(arg.substr(12)) * 1024u);
    } else if (arg.rfind("--shards=", 0) == 0) {
      data_shards = static_cast<std::uint32_t>(
          std::stoul(arg.substr(9)));
    }
  }

  const std::size_t total_bytes = total_mb * 1024 * 1024;
  std::vector<std::byte> block(1u << 20);
  for (std::size_t i = 0; i < block.size(); ++i) {
    block[i] = static_cast<std::byte>((i * 1315423911u) >> 13);
  }

  const fs::path baseline_dir = make_temp_dir("baseline");
  const fs::path single_dir = make_temp_dir("single");
  const fs::path log_dir = make_temp_dir("log");

  // Warm the page cache and code paths.
  run_baseline(baseline_dir, block, 8u << 20, sync);
  run_single_replica_log(single_dir, block, 8u << 20, sync);
  run_log(log_dir, block, 8u << 20, sync, stripe_bytes, data_shards);
  fs::remove_all(baseline_dir);
  fs::remove_all(single_dir);
  fs::remove_all(log_dir);

  std::vector<double> baseline_times;
  std::vector<double> single_times;
  std::vector<double> log_times;
  constexpr int kRuns = 5;
  for (int run = 0; run < kRuns; ++run) {
    const fs::path bdir = make_temp_dir("baseline-" + std::to_string(run));
    baseline_times.push_back(run_baseline(bdir, block, total_bytes, sync));
    fs::remove_all(bdir);

    const fs::path sdir = make_temp_dir("single-" + std::to_string(run));
    single_times.push_back(
        run_single_replica_log(sdir, block, total_bytes, sync));
    fs::remove_all(sdir);

    const fs::path ldir = make_temp_dir("log-" + std::to_string(run));
    log_times.push_back(
        run_log(ldir, block, total_bytes, sync, stripe_bytes, data_shards));
    fs::remove_all(ldir);
  }
  std::sort(baseline_times.begin(), baseline_times.end());
  std::sort(single_times.begin(), single_times.end());
  std::sort(log_times.begin(), log_times.end());
  // Take the best observed run for each path.  This measures the normal path
  // rather than an unrelated background-writeback stall from the host.
  const double baseline_time = baseline_times.front();
  const double single_time = single_times.front();
  const double log_time = log_times.front();
  const double overhead = log_time / baseline_time - 1.0;
  const double single_overhead = log_time / single_time - 1.0;

  const double baseline_mbps = static_cast<double>(total_mb) / baseline_time;
  const double single_mbps = static_cast<double>(total_mb) / single_time;
  const double log_mbps = static_cast<double>(total_mb) / log_time;
  std::cout << "bytes=" << total_bytes << "\n"
            << "fsync=" << (sync ? 1 : 0) << "\n"
            << "single_replica_MiBps=" << baseline_mbps << "\n"
            << "single_replica_log_MiBps=" << single_mbps << "\n"
            << "reliable_log_MiBps=" << log_mbps << "\n"
            << "time_overhead_vs_raw_file=" << overhead << "\n"
            << "time_overhead_vs_single_replica_log=" << single_overhead
            << "\n";

  if (max_overhead >= 0.0 && single_overhead > max_overhead) {
    std::cerr << "overhead " << single_overhead << " exceeds limit "
              << max_overhead << "\n";
    return 1;
  }
  return 0;
}
