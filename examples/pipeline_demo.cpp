// Small embeddable-style demonstration: 6 layer shards, tight budgets, K=2
// lookahead, two forward/backward rounds with simulated compute.  Prints the
// scheduling trace summary and exits non-zero if any invariant/coherence check
// fails.

#include "gsb/storage_manager.hpp"

#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
#include <vector>

using namespace gsb::storage;

namespace {
constexpr std::size_t kBytes = 4096;
constexpr std::uint64_t kLayers = 6;

std::uint8_t marker(int round, int pass, std::uint64_t layer) {
  return static_cast<std::uint8_t>((round * 31 + pass * 7 + layer * 3 + 0x10) &
                                   0xFF);
}
}  // namespace

int main() {
  StorageConfig config;
  config.nvme_dir = "./gsb_demo_nvme";
  config.device_budget_bytes = 3 * kBytes;
  config.pinned_pool_slots = 4;
  config.pinned_slot_bytes = kBytes;
  config.lookahead_k = 2;
  config.io_read_delay = std::chrono::milliseconds(3);
  config.io_write_delay = std::chrono::milliseconds(6);

  StorageManager manager(config);
  for (std::uint64_t id = 0; id < kLayers; ++id) {
    if (manager.register_shard_with_fill(id, kBytes,
                                         static_cast<std::uint8_t>(id + 1)) !=
        Status::Ok) {
      std::cerr << "registration failed for shard " << id << '\n';
      return 1;
    }
  }

  std::vector<std::uint64_t> forward;
  std::vector<std::uint64_t> backward;
  for (std::uint64_t id = 0; id < kLayers; ++id) {
    forward.push_back(id);
    backward.insert(backward.begin(), id);
  }

  const auto start = std::chrono::steady_clock::now();
  for (int round = 0; round < 2; ++round) {
    for (std::size_t i = 0; i < forward.size(); ++i) {
      manager.lookahead(forward, i);
      ShardLease lease = manager.acquire(forward[i]);
      if (!lease.ok()) {
        std::cerr << "acquire fwd " << forward[i] << " failed: "
                  << lease.message() << '\n';
        return 1;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
      std::memset(lease.data(), marker(round, 0, forward[i]), lease.size());
      lease.mark_dirty();
    }
    for (std::size_t i = 0; i < backward.size(); ++i) {
      manager.lookahead(backward, i);
      ShardLease lease = manager.acquire(backward[i]);
      if (!lease.ok()) {
        std::cerr << "acquire bwd " << backward[i] << " failed: "
                  << lease.message() << '\n';
        return 1;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
      std::memset(lease.data(), marker(round, 1, backward[i]), lease.size());
      lease.mark_dirty();
    }
  }
  if (manager.flush_dirty() != Status::Ok) {
    std::cerr << "flush failed\n";
    return 1;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();

  std::string report;
  if (!manager.check_invariants(&report)) {
    std::cerr << "invariant violation: " << report << '\n';
    return 1;
  }

  const Stats stats = manager.stats();
  std::cout << "pipeline demo OK in " << elapsed << "ms\n"
            << "  read jobs=" << stats.read_jobs_started
            << " write jobs=" << stats.write_jobs_started
            << " dedup reuses=" << stats.dedup_reuses
            << " raw barriers=" << stats.raw_barrier_waits
            << " evictions=" << stats.device_evictions
            << " peak device bytes=" << stats.peak_device_bytes
            << " (budget " << config.device_budget_bytes << ")\n"
            << "  peak pinned slots=" << stats.peak_pinned_slots
            << " (pool " << config.pinned_pool_slots << ")\n";
  return 0;
}
