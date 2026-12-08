#include "hot_handle/hot_handle.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace hot_handle;

namespace {

struct StressCounters {
  std::atomic<std::uint64_t> live_sets{0};
  std::atomic<std::uint64_t> unregistered{0};
  std::atomic<std::uint64_t> successful_reads{0};
  std::atomic<std::uint64_t> failed_reads{0};
};

class IndexSet {
public:
  static constexpr std::size_t kEntryCount = 96;

  IndexSet(std::uint64_t generation, StressCounters& counters)
      : generation_(generation), counters_(&counters) {
    for (std::size_t i = 0; i < kEntryCount; ++i) {
      keys_[i] = generation * 1'000'003ULL +
                 static_cast<std::uint64_t>(i) * 131ULL;
      fingerprints_[i] = mix(generation, i);
    }
    counters_->live_sets.fetch_add(1, std::memory_order_relaxed);
  }

  IndexSet(const IndexSet&) = delete;
  IndexSet& operator=(const IndexSet&) = delete;

  IndexSet(IndexSet&& other) noexcept
      : generation_(other.generation_),
        keys_(other.keys_),
        fingerprints_(other.fingerprints_),
        counters_(other.counters_),
        unregistered_(other.unregistered_) {
    other.counters_ = nullptr;
  }

  IndexSet& operator=(IndexSet&&) = delete;

  ~IndexSet() {
    if (counters_ != nullptr) {
      counters_->live_sets.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  std::uint64_t generation() const noexcept { return generation_; }
  std::uint64_t key_at(std::size_t index) const noexcept {
    return keys_[index];
  }
  std::uint64_t fingerprint_at(std::size_t index) const noexcept {
    return fingerprints_[index];
  }

  std::uint64_t binary_search(std::uint64_t key) const noexcept {
    std::size_t low = 0;
    std::size_t high = kEntryCount;
    while (low < high) {
      const std::size_t middle = low + (high - low) / 2;
      if (keys_[middle] == key) {
        return fingerprints_[middle];
      }
      if (keys_[middle] < key) {
        low = middle + 1;
      } else {
        high = middle;
      }
    }
    return 0;
  }

  void physical_unregister() noexcept {
    unregistered_ = true;
    counters_->unregistered.fetch_add(1, std::memory_order_relaxed);
    for (std::uint64_t& key : keys_) {
      key = 0xDEADBEEFDEADBEEFULL;
    }
    for (std::uint64_t& fingerprint : fingerprints_) {
      fingerprint = 0xCAFEBABECAFEBABEULL;
    }
  }

private:
  static std::uint64_t mix(std::uint64_t generation,
                           std::size_t index) noexcept {
    std::uint64_t value = generation +
                          static_cast<std::uint64_t>(index) *
                              0x9E3779B97F4A7C15ULL +
                          0xD1B54A32D192ED03ULL;
    value ^= value >> 30;
    value *= 0xBF58476D1CE4E5B9ULL;
    value ^= value >> 27;
    value *= 0x94D049BB133111EBULL;
    value ^= value >> 31;
    return value ^ 0x5A5A5A5A5A5A5A5AULL;
  }

  std::uint64_t generation_ = 0;
  std::array<std::uint64_t, kEntryCount> keys_{};
  std::array<std::uint64_t, kEntryCount> fingerprints_{};
  StressCounters* counters_ = nullptr;
  bool unregistered_ = false;
};

struct IndexReleaser {
  void release(IndexSet& index_set) noexcept {
    index_set.physical_unregister();
  }
};

struct Config {
  unsigned reader_count = 8;
  unsigned switcher_count = 1;
  std::uint64_t switches_per_switcher = 4'000;
  std::uint64_t reads_per_reader = 50'000;
  std::uint64_t settle_timeout_ms = 30'000;
};

unsigned environment_unsigned(const char* name, unsigned fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') {
    return fallback;
  }
  return static_cast<unsigned>(std::strtoul(value, nullptr, 10));
}

std::uint64_t environment_u64(const char* name, std::uint64_t fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') {
    return fallback;
  }
  return static_cast<std::uint64_t>(std::strtoull(value, nullptr, 10));
}

Config parse_config(int argc, char** argv) {
  Config config;
  config.reader_count = environment_unsigned("HG_STRESS_READERS",
                                              config.reader_count);
  config.switcher_count = environment_unsigned("HG_STRESS_SWITCHERS",
                                                config.switcher_count);
  config.switches_per_switcher = environment_u64(
      "HG_STRESS_SWITCHES", config.switches_per_switcher);
  config.reads_per_reader = environment_u64(
      "HG_STRESS_READ_OPS", config.reads_per_reader);
  config.settle_timeout_ms = environment_u64(
      "HG_STRESS_SETTLE_MS", config.settle_timeout_ms);

  for (int i = 1; i < argc; ++i) {
    const std::string argument = argv[i];
    if (argument == "--quick") {
      config.reader_count = 4;
      config.switcher_count = 1;
      config.switches_per_switcher = 256;
      config.reads_per_reader = 4'000;
      config.settle_timeout_ms = 10'000;
    } else if (argument.rfind("--readers=", 0) == 0) {
      config.reader_count = static_cast<unsigned>(
          std::strtoul(argument.substr(10).c_str(), nullptr, 10));
    } else if (argument.rfind("--switchers=", 0) == 0) {
      config.switcher_count = static_cast<unsigned>(
          std::strtoul(argument.substr(12).c_str(), nullptr, 10));
    } else if (argument.rfind("--switches=", 0) == 0) {
      config.switches_per_switcher =
          std::strtoull(argument.substr(11).c_str(), nullptr, 10);
    } else if (argument.rfind("--reads=", 0) == 0) {
      config.reads_per_reader =
          std::strtoull(argument.substr(8).c_str(), nullptr, 10);
    } else if (argument.rfind("--timeout-ms=", 0) == 0) {
      config.settle_timeout_ms =
          std::strtoull(argument.substr(13).c_str(), nullptr, 10);
    } else if (argument == "--help" || argument == "-h") {
      std::printf("usage: hot_handle_stress_test [--quick] "
                  "[--readers=N] [--switchers=N] [--switches=N] "
                  "[--reads=N] [--timeout-ms=N]\n");
    }
  }

  if (config.reader_count == 0) {
    config.reader_count = 1;
  }
  if (config.switcher_count == 0) {
    config.switcher_count = 1;
  }
  return config;
}

void wait_for_start(std::atomic<bool>& start_gate) {
  while (!start_gate.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
}

void run_reader(HandlePublisher<IndexSet, IndexReleaser>& publisher,
                HazardDomain& hazards, StressCounters& counters,
                std::uint64_t operations, std::uint64_t seed,
                std::atomic<bool>& start_gate,
                std::atomic<std::uint64_t>& failures) {
  wait_for_start(start_gate);

  ReaderContext context(hazards);
  std::mt19937_64 random(seed);

  for (std::uint64_t operation = 0; operation < operations; ++operation) {
    Snapshot<IndexSet, IndexReleaser> snapshot =
        publisher.acquire(context.slot());
    if (!snapshot.valid()) {
      failures.fetch_add(1, std::memory_order_relaxed);
      continue;
    }

    const IndexSet& index_set = *snapshot;
    const std::size_t entry =
        static_cast<std::size_t>(random() % IndexSet::kEntryCount);
    const std::uint64_t key = index_set.key_at(entry);
    const std::uint64_t expected = index_set.fingerprint_at(entry);
    const std::uint64_t actual = index_set.binary_search(key);

    if (actual != expected) {
      failures.fetch_add(1, std::memory_order_relaxed);
      std::fprintf(stderr,
                   "reader corruption: generation=%llu entry=%zu "
                   "expected=%016llx actual=%016llx\n",
                   static_cast<unsigned long long>(index_set.generation()),
                   entry,
                   static_cast<unsigned long long>(expected),
                   static_cast<unsigned long long>(actual));
      return;
    }

    counters.successful_reads.fetch_add(1, std::memory_order_relaxed);
    if ((operation & 4095ULL) == 0) {
      std::this_thread::yield();
    }
  }
}

void run_switcher(HandlePublisher<IndexSet, IndexReleaser>& publisher,
                  StressCounters& counters, std::uint64_t switches,
                  std::atomic<bool>& start_gate,
                  std::atomic<std::uint64_t>& next_generation,
                  std::atomic<std::uint64_t>& published) {
  wait_for_start(start_gate);

  for (std::uint64_t switch_index = 0; switch_index < switches;
       ++switch_index) {
    const std::uint64_t generation =
        next_generation.fetch_add(1, std::memory_order_relaxed);
    publisher.publish(IndexSet(generation, counters));
    published.fetch_add(1, std::memory_order_relaxed);

    if ((switch_index & 255ULL) == 0) {
      std::this_thread::yield();
    } else if ((switch_index & 63ULL) == 0) {
      std::this_thread::sleep_for(std::chrono::microseconds(20));
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  const Config config = parse_config(argc, argv);
  StressCounters counters;
  HazardDomain hazards;

  std::atomic<bool> start_gate{false};
  std::atomic<std::uint64_t> failures{0};
  std::atomic<std::uint64_t> next_generation{1};
  std::atomic<std::uint64_t> published{0};

  int result = 0;
  const std::uint64_t expected_published =
      1 + static_cast<std::uint64_t>(config.switcher_count) *
              config.switches_per_switcher;

  {
    HandlePublisher<IndexSet, IndexReleaser> publisher(IndexReleaser{},
                                                       hazards);

    publisher.publish(
        IndexSet(next_generation.fetch_add(1, std::memory_order_relaxed),
                 counters));
    published.fetch_add(1, std::memory_order_relaxed);

    std::vector<std::thread> readers;
    readers.reserve(config.reader_count);
    for (unsigned i = 0; i < config.reader_count; ++i) {
      readers.emplace_back(run_reader, std::ref(publisher), std::ref(hazards),
                           std::ref(counters), config.reads_per_reader,
                           0x1234'5678ULL + static_cast<std::uint64_t>(i) *
                                                0x9E37'79B9ULL,
                           std::ref(start_gate), std::ref(failures));
    }

    std::vector<std::thread> switchers;
    switchers.reserve(config.switcher_count);
    for (unsigned i = 0; i < config.switcher_count; ++i) {
      switchers.emplace_back(
          run_switcher, std::ref(publisher), std::ref(counters),
          config.switches_per_switcher,
          std::ref(start_gate), std::ref(next_generation),
          std::ref(published));
    }

    start_gate.store(true, std::memory_order_release);

    for (std::thread& thread : switchers) {
      thread.join();
    }
    for (std::thread& thread : readers) {
      thread.join();
    }

    const bool settled = publisher.wait_settled(
        std::chrono::milliseconds(config.settle_timeout_ms));

    std::printf(
        "stress result: readers=%u switchers=%u switches/switcher=%llu "
        "reads/reader=%llu published=%llu successful_reads=%llu "
        "failures=%llu unregistered=%llu live_sets=%llu settled=%d\n",
        config.reader_count, config.switcher_count,
        static_cast<unsigned long long>(config.switches_per_switcher),
        static_cast<unsigned long long>(config.reads_per_reader),
        static_cast<unsigned long long>(published.load()),
        static_cast<unsigned long long>(counters.successful_reads.load()),
        static_cast<unsigned long long>(failures.load()),
        static_cast<unsigned long long>(counters.unregistered.load()),
        static_cast<unsigned long long>(counters.live_sets.load()),
        settled ? 1 : 0);

    if (!settled) {
      std::fprintf(stderr, "stress failed: reclamation did not settle\n");
      result = 1;
    }
    if (failures.load() != 0) {
      result = 1;
    }
    if (published.load() != expected_published) {
      std::fprintf(stderr, "stress failed: published count mismatch\n");
      result = 1;
    }
    if (counters.unregistered.load() != expected_published - 1) {
      std::fprintf(stderr,
                   "stress failed: expected %llu deferred unregistrations, "
                   "got %llu\n",
                   static_cast<unsigned long long>(expected_published - 1),
                   static_cast<unsigned long long>(
                       counters.unregistered.load()));
      result = 1;
    }
    if (counters.live_sets.load() != 1) {
      std::fprintf(stderr,
                   "stress failed: expected one current live set, got %llu\n",
                   static_cast<unsigned long long>(
                       counters.live_sets.load()));
      result = 1;
    }
  }

  if (counters.unregistered.load() != expected_published) {
    std::fprintf(stderr,
                 "stress failed: shutdown unregistered %llu of %llu sets\n",
                 static_cast<unsigned long long>(counters.unregistered.load()),
                 static_cast<unsigned long long>(expected_published));
    result = 1;
  }
  if (counters.live_sets.load() != 0) {
    std::fprintf(stderr,
                 "stress failed: %llu sets remain live after shutdown\n",
                 static_cast<unsigned long long>(counters.live_sets.load()));
    result = 1;
  }

  if (result == 0) {
    std::printf("stress passed: zero corruption, zero leaked index sets\n");
  }
  return result;
}
