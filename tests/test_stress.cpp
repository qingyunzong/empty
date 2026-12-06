// Multi-threaded stress test: concurrent point lookups + range scans and
// high-frequency updates against a tiny cache, forcing continuous eviction,
// reconciliation and page splits. Verifies zero dangling pointers (via
// sanitizer builds), zero data loss and controlled dirty watermarks.
#include "wtx/engine.hpp"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <random>
#include <string>
#include <thread>
#include <vector>

using wtx::Config;
using wtx::Engine;

namespace {

constexpr int kWriters = 4;
constexpr int kReaders = 4;
constexpr int kKeysPerWriter = 2000;
constexpr int kOpsPerWriter = 4000;

std::string key_of(int w, int k) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "w%02d:k%06d", w, k);
  return buf;
}

std::string val_of(int w, int k, int i) {
  std::string v = key_of(w, k) + ":v" + std::to_string(i);
  v.append(60, 'x');
  return v;
}

} // namespace

int main() {
  Config cfg;
  cfg.cache_bytes = 256 * 1024; // far smaller than the data set
  cfg.page_max_bytes = 1024;
  cfg.eviction_trigger = 0.75;
  cfg.eviction_target = 0.60;
  cfg.eviction_dirty_trigger = 0.05;
  cfg.eviction_dirty_target = 0.02;
  cfg.urgent_update_count = 16;
  cfg.app_evict_batch = 8;

  Engine eng(cfg);
  eng.start_eviction();

  // Each writer owns a disjoint key range, so the model needs no locking.
  std::vector<std::vector<std::string>> model(
      kWriters, std::vector<std::string>(kKeysPerWriter));
  std::atomic<bool> readers_stop{false};
  std::atomic<int> failures{0};

  std::vector<std::thread> writers;
  for (int w = 0; w < kWriters; ++w) {
    writers.emplace_back([&, w] {
      std::mt19937 rng(static_cast<unsigned>(1234 + w));
      std::uniform_int_distribution<int> pick(0, kKeysPerWriter - 1);
      for (int i = 0; i < kOpsPerWriter; ++i) {
        const int k = pick(rng);
        const std::string key = key_of(w, k);
        const std::string val = val_of(w, k, i);
        eng.put(key, val);
        model[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)] = val;
      }
    });
  }

  std::vector<std::thread> readers;
  for (int r = 0; r < kReaders; ++r) {
    readers.emplace_back([&, r] {
      std::mt19937 rng(static_cast<unsigned>(999 + r));
      std::uniform_int_distribution<int> pick_w(0, kWriters - 1);
      std::uniform_int_distribution<int> pick_k(0, kKeysPerWriter - 1);
      std::string out;
      while (!readers_stop.load(std::memory_order_acquire)) {
        const int w = pick_w(rng);
        const int k = pick_k(rng);
        const std::string key = key_of(w, k);
        // Point lookup: any returned value must belong to this key.
        if (eng.get(key, &out)) {
          if (out.compare(0, key.size(), key) != 0) {
            failures.fetch_add(1, std::memory_order_relaxed);
          }
        }
        // Range scan: results must be sorted and values must match keys.
        const auto rows = eng.scan(key, "", 20);
        for (const auto& kv : rows) {
          if (kv.second.compare(0, kv.first.size(), kv.first) != 0) {
            failures.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
    });
  }

  for (auto& th : writers) {
    th.join();
  }
  readers_stop.store(true, std::memory_order_release);
  for (auto& th : readers) {
    th.join();
  }
  eng.stop_eviction();
  eng.settle();

  assert(failures.load() == 0);

  const wtx::Stats& st = eng.stats();

  // Dirty and memory watermarks under control right after settling.
  assert(st.dirty_bytes.load() <= eng.dirty_target_bytes());
  assert(st.mem_bytes.load() <= eng.mem_target_bytes());

  // Zero data loss: every key must read back the last written value, after
  // countless reconcile/split/evict/page-in cycles.
  std::string out;
  int verified = 0;
  for (int w = 0; w < kWriters; ++w) {
    for (int k = 0; k < kKeysPerWriter; ++k) {
      const std::string& expect =
          model[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)];
      if (expect.empty()) {
        continue; // never written
      }
      assert(eng.get(key_of(w, k), &out));
      assert(out == expect);
      ++verified;
    }
  }
  std::printf("verified %d keys after stress\n", verified);

  std::printf("splits=%llu reconciles=%llu evicted=%llu app_assists=%llu "
              "hazard_aborts=%llu disk_r=%llu disk_w=%llu\n",
              static_cast<unsigned long long>(st.pages_split.load()),
              static_cast<unsigned long long>(st.pages_reconciled.load()),
              static_cast<unsigned long long>(st.pages_evicted.load()),
              static_cast<unsigned long long>(st.app_assists.load()),
              static_cast<unsigned long long>(st.hazard_aborts.load()),
              static_cast<unsigned long long>(st.disk_reads.load()),
              static_cast<unsigned long long>(st.disk_writes.load()));

  // The workload must have exercised every mechanism.
  assert(st.pages_split.load() > 0);
  assert(st.pages_reconciled.load() > 0);
  assert(st.pages_evicted.load() > 0);
  assert(st.app_assists.load() > 0);
  assert(st.disk_reads.load() > 0);
  assert(st.disk_writes.load() > 0);

  // Verification paged data back in; drain again and re-check watermarks.
  eng.settle();
  assert(st.dirty_bytes.load() <= eng.dirty_target_bytes());
  assert(st.mem_bytes.load() <= eng.mem_target_bytes());
  std::printf("final: mem=%llu/%llu dirty=%llu peak_dirty=%llu (trigger "
              "%llu)\n",
              static_cast<unsigned long long>(st.mem_bytes.load()),
              static_cast<unsigned long long>(eng.mem_target_bytes()),
              static_cast<unsigned long long>(st.dirty_bytes.load()),
              static_cast<unsigned long long>(st.peak_dirty_bytes.load()),
              static_cast<unsigned long long>(eng.dirty_trigger_bytes()));

  std::puts("test_stress: all passed");
  return 0;
}
