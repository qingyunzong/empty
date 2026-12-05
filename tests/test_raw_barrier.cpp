// Verifies the RAW (read-after-write) consistency barrier for dirty swap-out:
//  1. a fast re-acquire of a shard whose slow writeback is in flight blocks
//     until durability and then observes the newest bytes (no dirty read);
//  2. with RawMode::HandoffQueued, a write still queued behind a blocked worker
//     is cancelled and the authoritative memory buffer is handed over directly,
//     with zero started write I/O and a later durable write of the same bytes;
//  3. a concurrent caller thread hits the same barrier and completes correctly.

#include "gsb_test.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using namespace gsb::storage;
using namespace gsb_test_helpers;

namespace {
constexpr std::size_t kBytes = 4096;

void write_pattern(ShardLease& lease, std::uint8_t value) {
  std::memset(lease.data(), static_cast<int>(value), lease.size());
  lease.mark_dirty();
}

// A gate that blocks an I/O worker inside on_io_start for shard 999.
struct StartGate {
  std::mutex mutex;
  std::condition_variable cv;
  bool entered = false;
  bool released = false;
};

void wait_for_phase(const StorageManager& manager, std::uint64_t id,
                    JobPhase phase, int timeout_ms) {
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  while (Clock::now() < deadline) {
    const Snapshot snapshot = manager.snapshot();
    const ShardInfo* info = find_shard(snapshot, id);
    if (info != nullptr && info->active_job == phase) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}
}  // namespace

GSB_TEST(raw_wait_for_durable_barrier_returns_fresh_data) {
  gsb_test::TempDir temp_dir("raw_wait");

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 2u * kBytes;
  config.pinned_pool_slots = 4;
  config.pinned_slot_bytes = kBytes;
  config.lookahead_k = 1;
  config.io_read_delay = std::chrono::milliseconds(2);
  config.io_write_delay = std::chrono::milliseconds(150);
  config.raw_mode = RawMode::WaitForDurable;

  StorageManager manager(config);
  REQUIRE(manager.register_shard_with_fill(1, kBytes, 0xAA) == Status::Ok);
  REQUIRE(manager.register_shard_with_fill(2, kBytes, 0x22) == Status::Ok);
  REQUIRE(manager.register_shard_with_fill(3, kBytes, 0x33) == Status::Ok);

  {
    ShardLease first = manager.acquire(1);
    REQUIRE(first.ok());
    REQUIRE(buffer_equals_fill(first, 0xAA));
    write_pattern(first, 0xBB);
  }
  {
    ShardLease layer2 = manager.acquire(2);
    REQUIRE(layer2.ok());
    REQUIRE(buffer_equals_fill(layer2, 0x22));
  }
  {
    // Acquiring shard 3 fills the 2-shard device budget and evicts LRU shard 1,
    // starting the slow dirty writeback.
    ShardLease layer3 = manager.acquire(3);
    REQUIRE(layer3.ok());
    REQUIRE(buffer_equals_fill(layer3, 0x33));
  }

  const auto raw_begin = Clock::now();
  ShardLease reread = manager.acquire(1);
  const auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             Clock::now() - raw_begin)
                             .count();

  REQUIRE(reread.ok());
  REQUIRE(buffer_equals_fill(reread, 0xBB));
  // The acquire really crossed the in-flight write barrier (150ms injected).
  REQUIRE(waited_ms >= 90);

  const Stats stats = manager.stats();
  REQUIRE(stats.raw_barrier_waits >= 1u);

  reread.release();
  REQUIRE(manager.drain() == Status::Ok);
  REQUIRE(manager.check_invariants());

  const std::vector<std::uint8_t> on_disk = read_nvme_file(manager, 1);
  REQUIRE_EQ(on_disk.size(), kBytes);
  for (std::uint8_t byte : on_disk) {
    REQUIRE(byte == 0xBB);
  }
  std::cout << "    info: RAW barrier wait=" << waited_ms << "ms\n";
}

GSB_TEST(raw_handoff_queued_write_from_memory_buffer) {
  gsb_test::TempDir temp_dir("raw_handoff");

  auto gate = std::make_shared<StartGate>();
  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 4u * kBytes;
  config.pinned_pool_slots = 6;
  config.pinned_slot_bytes = kBytes;
  config.io_read_delay = std::chrono::milliseconds(0);
  config.io_write_delay = std::chrono::milliseconds(0);
  config.raw_mode = RawMode::HandoffQueued;
  config.on_io_start = [gate](std::uint64_t shard_id, IoOp op) {
    if (shard_id == 999 && op == IoOp::Read) {
      std::unique_lock<std::mutex> lock(gate->mutex);
      gate->entered = true;
      gate->cv.notify_all();
      gate->cv.wait(lock, [&] { return gate->released; });
    }
  };

  StorageManager manager(config);
  REQUIRE(manager.register_shard_with_fill(1, kBytes, 0xAA) == Status::Ok);
  REQUIRE(manager.register_shard_with_fill(2, kBytes, 0x22) == Status::Ok);
  REQUIRE(manager.register_shard_with_fill(3, kBytes, 0x33) == Status::Ok);
  REQUIRE(manager.register_shard_with_fill(999, kBytes, 0x99) == Status::Ok);

  // Stage three dirty/resident shards while the worker is free (budget fits).
  {
    ShardLease first = manager.acquire(1);
    REQUIRE(first.ok());
    REQUIRE(buffer_equals_fill(first, 0xAA));
    write_pattern(first, 0xBB);
  }
  {
    ShardLease layer2 = manager.acquire(2);
    REQUIRE(layer2.ok());
    REQUIRE(buffer_equals_fill(layer2, 0x22));
  }
  {
    ShardLease layer3 = manager.acquire(3);
    REQUIRE(layer3.ok());
    REQUIRE(buffer_equals_fill(layer3, 0x33));
  }

  // Block the single I/O worker inside a barrier read, then queue shard 1's
  // writeback behind it via explicit eviction.
  REQUIRE(manager.prefetch(999) == Status::Ok);
  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    gate->cv.wait(lock, [&] { return gate->entered; });
  }

  REQUIRE(manager.evict(1) == Status::Ok);
  wait_for_phase(manager, 1, JobPhase::Queued, 2000);
  {
    const Snapshot snapshot = manager.snapshot();
    const ShardInfo* info = find_shard(snapshot, 1);
    REQUIRE(info != nullptr);
    REQUIRE(info->state == ShardState::Evicting);
    REQUIRE(info->active_job == JobPhase::Queued);
    REQUIRE_EQ(info->write_io_count, 0u);
  }

  const auto begin = Clock::now();
  ShardLease handoff_lease = manager.acquire(1);
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               Clock::now() - begin)
                               .count();

  REQUIRE(handoff_lease.ok());
  REQUIRE(buffer_equals_fill(handoff_lease, 0xBB));
  REQUIRE(elapsed_ms < 100);
  const Stats stats_after_handoff = manager.stats();
  REQUIRE_EQ(stats_after_handoff.raw_handoffs, 1u);
  REQUIRE_EQ(stats_after_handoff.raw_barrier_waits, 0u);
  {
    const Snapshot snapshot = manager.snapshot();
    const ShardInfo* info = find_shard(snapshot, 1);
    REQUIRE(info != nullptr);
    REQUIRE(info->state == ShardState::OnDevice);
    REQUIRE(info->dirty);
    REQUIRE_EQ(info->write_io_count, 0u);
    REQUIRE_EQ(info->pin_count, 1);
  }
  handoff_lease.release();

  // Release the blocked barrier job; the superseded queued write was cancelled.
  {
    std::lock_guard<std::mutex> lock(gate->mutex);
    gate->released = true;
  }
  gate->cv.notify_all();
  REQUIRE(manager.drain() == Status::Ok);
  REQUIRE(manager.check_invariants());

  // The handoff kept the dirty data resident; a later eviction persists it.
  REQUIRE(manager.evict(1) == Status::Ok);
  REQUIRE(manager.drain() == Status::Ok);
  const std::vector<std::uint8_t> on_disk = read_nvme_file(manager, 1);
  REQUIRE_EQ(on_disk.size(), kBytes);
  for (std::uint8_t byte : on_disk) {
    REQUIRE(byte == 0xBB);
  }
  REQUIRE(manager.check_invariants());
  std::cout << "    info: queued handoff acquire=" << elapsed_ms << "ms\n";
}

GSB_TEST(raw_barrier_from_concurrent_caller_thread) {
  gsb_test::TempDir temp_dir("raw_concurrent");

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 2u * kBytes;
  config.pinned_pool_slots = 4;
  config.pinned_slot_bytes = kBytes;
  config.io_read_delay = std::chrono::milliseconds(1);
  config.io_write_delay = std::chrono::milliseconds(120);
  config.raw_mode = RawMode::WaitForDurable;

  StorageManager manager(config);
  REQUIRE(manager.register_shard_with_fill(1, kBytes, 0xAA) == Status::Ok);
  REQUIRE(manager.register_shard_with_fill(2, kBytes, 0x22) == Status::Ok);
  REQUIRE(manager.register_shard_with_fill(3, kBytes, 0x33) == Status::Ok);

  {
    ShardLease first = manager.acquire(1);
    REQUIRE(first.ok());
    write_pattern(first, 0xCC);
  }
  {
    ShardLease layer2 = manager.acquire(2);
    REQUIRE(layer2.ok());
  }
  {
    ShardLease layer3 = manager.acquire(3);
    REQUIRE(layer3.ok());
  }

  struct ThreadResult {
    bool ok = false;
    bool correct = false;
    Status status = Status::InternalError;
  } result;
  std::thread caller([&] {
    ShardLease lease = manager.acquire(1);
    result.status = lease.status();
    result.ok = lease.ok();
    result.correct = lease.ok() && buffer_equals_fill(lease, 0xCC);
    lease.release();
  });
  caller.join();

  REQUIRE(result.ok);
  REQUIRE(result.correct);
  REQUIRE(manager.drain() == Status::Ok);
  const std::vector<std::uint8_t> on_disk = read_nvme_file(manager, 1);
  REQUIRE_EQ(on_disk.size(), kBytes);
  for (std::uint8_t byte : on_disk) {
    REQUIRE(byte == 0xCC);
  }
  REQUIRE(manager.check_invariants());
}

GSB_MAIN()
