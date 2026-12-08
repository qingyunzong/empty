#include "ttlstore/store.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>

using namespace ttlstore;

namespace {

[[nodiscard]] std::size_t parse_size(const char* text, const char* name) {
  char* end = nullptr;
  const auto value = std::strtoull(text, &end, 10);
  if (end == nullptr || *end != '\0') {
    std::cerr << "invalid " << name << ": " << text << '\n';
    std::exit(2);
  }
  return static_cast<std::size_t>(value);
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t entries = 1'000'000;
  double max_purge_ms = 50.0;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--entries") == 0 && i + 1 < argc) {
      entries = parse_size(argv[++i], "entries");
    } else if (std::strcmp(argv[i], "--max-purge-ms") == 0 && i + 1 < argc) {
      max_purge_ms = std::strtod(argv[++i], nullptr);
    }
  }

  Options options;
  options.clock = std::make_shared<ManualClock>(0);
  options.active_segment_max_entries = 4096;
  options.max_merge_entries = 65536;
  options.merge_window_ns = 1'000'000'000'000LL;
  options.cold_after_ns = 1'000'000'000'000LL;
  options.async_reclaim = false;
  Store store(options);

  const auto insert_start = std::chrono::steady_clock::now();
  std::string key;
  key.reserve(32);
  for (std::size_t i = 0; i < entries; ++i) {
    key.assign("key-");
    key.append(std::to_string(i));
    store.put_until(key, "payload", 1'000);
  }
  const auto insert_end = std::chrono::steady_clock::now();
  const auto snapshot_before = store.snapshot();
  if (!store.verify()) {
    std::cerr << "metadata invariant check failed before purge\n";
    return 1;
  }

  const auto purge_start = std::chrono::steady_clock::now();
  const auto report = store.purge_expired(2'000);
  const auto purge_end = std::chrono::steady_clock::now();
  const auto reclaim_start = std::chrono::steady_clock::now();
  store.reclaim_now();
  const auto reclaim_end = std::chrono::steady_clock::now();

  const auto insert_ms =
      std::chrono::duration<double, std::milli>(insert_end - insert_start).count();
  const auto purge_ms =
      std::chrono::duration<double, std::milli>(purge_end - purge_start).count();
  const auto reclaim_ms =
      std::chrono::duration<double, std::milli>(reclaim_end - reclaim_start).count();

  std::cout << "entries=" << entries << '\n';
  std::cout << "segments_before=" << snapshot_before.segments.size()
            << " active_before=" << (snapshot_before.active.has_value() ? 1 : 0)
            << '\n';
  std::cout << "removed_segments=" << report.removed_segments
            << " removed_entries=" << report.removed_entries
            << " pruned_tombstones=" << report.pruned_tombstones << '\n';
  std::cout << "insert_ms=" << insert_ms << '\n';
  std::cout << "purge_ms=" << purge_ms << '\n';
  std::cout << "reclaim_ms=" << reclaim_ms << '\n';

  const bool complete = report.removed_entries == entries;
  const bool fast_enough = purge_ms <= max_purge_ms;
  if (!complete || !fast_enough || !store.verify()) {
    std::cerr << "benchmark failed: complete=" << complete
              << " fast_enough=" << fast_enough
              << " purge_limit_ms=" << max_purge_ms << '\n';
    return 1;
  }
  return 0;
}
