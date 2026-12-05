// Verifies:
//  - hard device-byte and pinned-slot budgets never exceeded across multiple
//    forward/backward rounds (with a dynamically reordered sequence on one round);
//  - every acquire sees the latest marker even after eviction + NVMe reload;
//  - asynchronous I/O intervals overlap simulated per-layer compute intervals;
//  - all dirty markers are durable in the NVMe files after flush.

#include "gsb_test.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace gsb::storage;
using namespace gsb_test_helpers;

namespace {

constexpr std::size_t kShardBytes = 4096;
constexpr std::size_t kLayerCount = 8;
constexpr int kIterations = 3;
constexpr std::size_t kDeviceBudget = 3 * kShardBytes;
constexpr std::size_t kPinnedSlots = 4;

struct ComputeSpan {
  Clock::time_point begin;
  Clock::time_point end;
};

void run_layer_step(StorageManager& manager,
                    const std::vector<std::uint64_t>& sequence,
                    std::size_t index, int iteration, int pass,
                    std::vector<std::uint8_t>& expected,
                    std::vector<ComputeSpan>& spans, int compute_ms) {
  manager.lookahead(sequence, index);
  const std::uint64_t id = sequence[index];

  ShardLease lease = manager.acquire(id);
  REQUIRE(lease.ok());
  REQUIRE(buffer_equals_fill(lease, expected[static_cast<std::size_t>(id)]));

  const auto begin = Clock::now();
  std::this_thread::sleep_for(std::chrono::milliseconds(compute_ms));
  const std::uint8_t marker = marker_byte(iteration, pass, id);
  std::memset(lease.data(), static_cast<int>(marker), lease.size());
  lease.mark_dirty();
  const auto end = Clock::now();
  spans.push_back({begin, end});
  expected[static_cast<std::size_t>(id)] = marker;

  lease.release();

  std::string report;
  REQUIRE(manager.check_invariants(&report));
  const Snapshot snapshot = manager.snapshot();
  REQUIRE(snapshot.device_used_bytes <= snapshot.device_budget_bytes);
  REQUIRE(snapshot.pinned_used_slots <= snapshot.pinned_pool_slots);
}

}  // namespace

GSB_TEST(budget_multi_round_forward_backward_pipeline_overlap) {
  gsb_test::TempDir temp_dir("budget_pipeline");

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = kDeviceBudget;
  config.pinned_pool_slots = kPinnedSlots;
  config.pinned_slot_bytes = kShardBytes;
  config.lookahead_k = 2;
  config.io_read_delay = std::chrono::milliseconds(8);
  config.io_write_delay = std::chrono::milliseconds(22);
  config.io_threads = 1;
  config.raw_mode = RawMode::WaitForDurable;

  StorageManager manager(config);
  for (std::uint64_t id = 0; id < kLayerCount; ++id) {
    REQUIRE(manager.register_shard_with_fill(id, kShardBytes, seed_byte(id)) ==
            Status::Ok);
  }

  std::vector<std::uint8_t> expected(kLayerCount);
  for (std::uint64_t id = 0; id < kLayerCount; ++id) {
    expected[static_cast<std::size_t>(id)] = seed_byte(id);
  }

  std::atomic<bool> monitor_stop{false};
  std::atomic<std::size_t> sampled_device_peak{0};
  std::atomic<std::size_t> sampled_pinned_peak{0};
  std::thread monitor([&] {
    while (!monitor_stop.load(std::memory_order_relaxed)) {
      const Snapshot snapshot = manager.snapshot();
      std::size_t previous = sampled_device_peak.load(std::memory_order_relaxed);
      while (snapshot.device_used_bytes > previous &&
             !sampled_device_peak.compare_exchange_weak(
                 previous, snapshot.device_used_bytes,
                 std::memory_order_relaxed)) {
      }
      previous = sampled_pinned_peak.load(std::memory_order_relaxed);
      while (snapshot.pinned_used_slots > previous &&
             !sampled_pinned_peak.compare_exchange_weak(
                 previous, snapshot.pinned_used_slots,
                 std::memory_order_relaxed)) {
      }
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  });

  std::vector<ComputeSpan> compute_spans;
  compute_spans.reserve(static_cast<std::size_t>(kIterations) * 2 *
                        kLayerCount);
  const auto wall_begin = Clock::now();

  for (int iteration = 0; iteration < kIterations; ++iteration) {
    std::vector<std::uint64_t> forward;
    forward.reserve(kLayerCount);
    if (iteration == 1) {
      // Dynamic (runtime-chosen) execution order, different from the static
      // ascending sequence used on the other rounds.
      const std::vector<std::uint64_t> dynamic = {0, 2, 1, 4, 3, 6, 5, 7};
      forward = dynamic;
    } else {
      for (std::uint64_t id = 0; id < kLayerCount; ++id) {
        forward.push_back(id);
      }
    }

    for (std::size_t i = 0; i < forward.size(); ++i) {
      run_layer_step(manager, forward, i, iteration, /*pass=*/0, expected,
                     compute_spans, /*compute_ms=*/10);
    }

    std::vector<std::uint64_t> backward;
    backward.reserve(kLayerCount);
    for (std::int64_t id = static_cast<std::int64_t>(kLayerCount) - 1;
         id >= 0; --id) {
      backward.push_back(static_cast<std::uint64_t>(id));
    }
    for (std::size_t i = 0; i < backward.size(); ++i) {
      run_layer_step(manager, backward, i, iteration, /*pass=*/1, expected,
                     compute_spans, /*compute_ms=*/10);
    }
  }

  REQUIRE(manager.flush_dirty() == Status::Ok);
  const auto wall_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() -
                                                             wall_begin)
          .count();

  monitor_stop.store(true, std::memory_order_relaxed);
  monitor.join();

  const Stats stats = manager.stats();
  REQUIRE(stats.peak_device_bytes <= kDeviceBudget);
  REQUIRE(stats.peak_pinned_slots <= kPinnedSlots);
  REQUIRE(sampled_device_peak.load() <= kDeviceBudget);
  REQUIRE(sampled_pinned_peak.load() <= kPinnedSlots);
  REQUIRE(manager.check_invariants());

  // Every NVMe file must hold the last marker written for that shard.
  for (std::uint64_t id = 0; id < kLayerCount; ++id) {
    const std::vector<std::uint8_t> on_disk = read_nvme_file(manager, id);
    REQUIRE_EQ(on_disk.size(), kShardBytes);
    for (std::size_t i = 0; i < on_disk.size(); ++i) {
      REQUIRE(on_disk[i] == expected[static_cast<std::size_t>(id)]);
    }
  }

  // Pipeline overlap: completed I/O jobs whose execution interval intersects
  // at least one simulated compute interval.
  std::size_t overlapping_jobs = 0;
  std::size_t overlapping_writebacks = 0;
  const std::vector<JobTrace> traces = manager.job_traces();
  for (const JobTrace& trace : traces) {
    if (trace.result != JobPhase::Done ||
        trace.started_at.time_since_epoch().count() == 0) {
      continue;
    }
    const TimeInterval io_interval{trace.started_at, trace.finished_at};
    bool overlaps = false;
    for (const ComputeSpan& span : compute_spans) {
      if (intervals_overlap(io_interval, {span.begin, span.end})) {
        overlaps = true;
        break;
      }
    }
    if (overlaps) {
      ++overlapping_jobs;
      if (trace.op == IoOp::Write) {
        ++overlapping_writebacks;
      }
    }
  }

  std::cout << "    info: rounds=" << kIterations << " layers=" << kLayerCount
            << " wall=" << wall_ms << "ms read_jobs=" << stats.read_jobs_started
            << " write_jobs=" << stats.write_jobs_started
            << " overlapping_io=" << overlapping_jobs
            << " overlapping_writeback=" << overlapping_writebacks
            << " peak_device=" << stats.peak_device_bytes
            << " peak_slots=" << stats.peak_pinned_slots << '\n';

  REQUIRE(overlapping_jobs >= 12u);
  REQUIRE(overlapping_writebacks >= 3u);
  REQUIRE(stats.dirty_writebacks >= kLayerCount);
  REQUIRE(stats.failed_jobs == 0u);
}

GSB_TEST(multithreaded_io_pool_stress_under_tight_budgets) {
  gsb_test::TempDir temp_dir("budget_stress_mt");

  constexpr std::size_t kStressBytes = 2048;
  constexpr std::uint64_t kStressLayers = 24;
  constexpr std::size_t kStressDeviceBudget = 6 * kStressBytes;
  constexpr std::size_t kStressSlots = 6;

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = kStressDeviceBudget;
  config.pinned_pool_slots = kStressSlots;
  config.pinned_slot_bytes = 0;  // auto-size slots to the largest shard
  config.lookahead_k = 3;
  config.io_read_delay = std::chrono::milliseconds(2);
  config.io_write_delay = std::chrono::milliseconds(5);
  config.io_threads = 4;

  StorageManager manager(config);
  for (std::uint64_t id = 0; id < kStressLayers; ++id) {
    REQUIRE(manager.register_shard_with_fill(id, kStressBytes, seed_byte(id)) ==
            Status::Ok);
  }

  std::vector<std::uint8_t> expected(kStressLayers);
  for (std::uint64_t id = 0; id < kStressLayers; ++id) {
    expected[static_cast<std::size_t>(id)] = seed_byte(id);
  }

  for (int iteration = 0; iteration < 2; ++iteration) {
    std::vector<std::uint64_t> sequence;
    sequence.reserve(kStressLayers);
    for (std::uint64_t id = 0; id < kStressLayers; ++id) {
      sequence.push_back(iteration == 0 ? id
                                        : (kStressLayers - 1 - id));
    }
    for (std::size_t i = 0; i < sequence.size(); ++i) {
      manager.lookahead(sequence, i);
      const std::uint64_t id = sequence[i];
      ShardLease lease = manager.acquire(id);
      REQUIRE(lease.ok());
      REQUIRE(buffer_equals_fill(
          lease, expected[static_cast<std::size_t>(id)]));
      const std::uint8_t marker = marker_byte(iteration, i & 1, id);
      std::memset(lease.data(), static_cast<int>(marker), lease.size());
      lease.mark_dirty();
      expected[static_cast<std::size_t>(id)] = marker;
      lease.release();
      REQUIRE(manager.check_invariants());
    }
  }

  REQUIRE(manager.flush_dirty() == Status::Ok);
  REQUIRE(manager.take_background_errors().empty());

  const Stats stats = manager.stats();
  REQUIRE(stats.peak_device_bytes <= kStressDeviceBudget);
  REQUIRE(stats.peak_pinned_slots <= kStressSlots);
  REQUIRE(stats.failed_jobs == 0u);
  REQUIRE(manager.check_invariants());

  for (std::uint64_t id = 0; id < kStressLayers; ++id) {
    const std::vector<std::uint8_t> on_disk = read_nvme_file(manager, id);
    REQUIRE_EQ(on_disk.size(), kStressBytes);
    for (std::size_t i = 0; i < on_disk.size(); ++i) {
      REQUIRE(on_disk[i] == expected[static_cast<std::size_t>(id)]);
    }
  }
  std::cout << "    info: mt stress reads=" << stats.read_jobs_started
            << " writes=" << stats.write_jobs_started
            << " peak_device=" << stats.peak_device_bytes
            << " peak_slots=" << stats.peak_pinned_slots << '\n';
}

GSB_MAIN()
