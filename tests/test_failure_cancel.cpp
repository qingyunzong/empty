// Verifies safe asynchronous failure and cancellation handling:
//  - a failing prefetch is reported, releases its slot, and a retry succeeds;
//  - a failing dirty writeback recovers the authoritative bytes into memory,
//    drain() reports the error, and a later flush persists the data;
//  - cancelling queued speculative prefetches releases every reserved slot and
//    leaves the manager fully usable;
//  - cancelling a job parked at the pause gate settles cleanly on resume;
//  - shutdown drains in-flight/queued work, joins workers and is idempotent;
//  - unknown shard acquires return NotFound without touching budgets.

#include "gsb_test.hpp"
#include "test_helpers.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

using namespace gsb::storage;
using namespace gsb_test_helpers;

namespace {
constexpr std::size_t kBytes = 4096;

struct FaultControl {
  std::atomic<int> read_seven_calls{0};
  std::atomic<bool> fail_read_seven_once{true};
  std::atomic<int> write_three_calls{0};
  std::atomic<bool> fail_write_three_once{true};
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

GSB_TEST(prefetch_failure_reports_and_retries) {
  gsb_test::TempDir temp_dir("fault_read");
  FaultControl faults;

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 1u << 20;
  config.pinned_pool_slots = 8;
  config.pinned_slot_bytes = kBytes;
  config.io_read_delay = std::chrono::milliseconds(2);
  config.fault_inject = [&faults](std::uint64_t id, IoOp op) -> bool {
    if (id == 7 && op == IoOp::Read) {
      const int call = faults.read_seven_calls.fetch_add(1);
      return faults.fail_read_seven_once.load() && call == 0;
    }
    return false;
  };

  StorageManager manager(config);
  for (std::uint64_t id = 0; id < 8; ++id) {
    REQUIRE(manager.register_shard_with_fill(id, kBytes, seed_byte(id)) ==
            Status::Ok);
  }

  ShardLease lease = manager.acquire(7);
  REQUIRE(lease.ok());
  REQUIRE(buffer_equals_fill(lease, seed_byte(7)));
  lease.release();

  const std::vector<std::string> errors = manager.take_background_errors();
  REQUIRE(!errors.empty());
  bool mentions_seven = false;
  for (const std::string& message : errors) {
    if (message.find("shard 7") != std::string::npos) {
      mentions_seven = true;
    }
  }
  REQUIRE(mentions_seven);

  const Stats stats = manager.stats();
  REQUIRE(stats.failed_jobs >= 1u);
  REQUIRE(manager.check_invariants());

  // Unknown ids are a clean foreground error.
  ShardLease missing = manager.acquire(99999);
  REQUIRE(!missing.ok());
  REQUIRE(missing.status() == Status::NotFound);
  REQUIRE(manager.check_invariants());
}

GSB_TEST(dirty_write_failure_recovers_and_reflush_persists) {
  gsb_test::TempDir temp_dir("fault_write");
  FaultControl faults;

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 1u << 20;
  config.pinned_pool_slots = 4;
  config.pinned_slot_bytes = kBytes;
  config.io_write_delay = std::chrono::milliseconds(2);
  config.fault_inject = [&faults](std::uint64_t id, IoOp op) -> bool {
    if (id == 3 && op == IoOp::Write) {
      const int call = faults.write_three_calls.fetch_add(1);
      return faults.fail_write_three_once.load() && call == 0;
    }
    return false;
  };

  StorageManager manager(config);
  REQUIRE(manager.register_shard_with_fill(3, kBytes, 0x33) == Status::Ok);

  {
    ShardLease lease = manager.acquire(3);
    REQUIRE(lease.ok());
    REQUIRE(buffer_equals_fill(lease, 0x33));
    std::memset(lease.data(), 0xCC, lease.size());
    lease.mark_dirty();
  }

  REQUIRE(manager.evict(3) == Status::Ok);
  REQUIRE(manager.drain() == Status::IoError);

  const std::vector<std::string> errors = manager.take_background_errors();
  REQUIRE(!errors.empty());

  const Snapshot recovered = manager.snapshot();
  const ShardInfo* info = find_shard(recovered, 3);
  REQUIRE(info != nullptr);
  REQUIRE(info->dirty);
  REQUIRE_EQ(info->pin_count, 0);
  REQUIRE(info->state == ShardState::OnDevice);
  REQUIRE(manager.check_invariants());

  faults.fail_write_three_once.store(false);
  REQUIRE(manager.flush_dirty() == Status::Ok);
  REQUIRE(manager.check_invariants());

  const std::vector<std::uint8_t> on_disk = read_nvme_file(manager, 3);
  REQUIRE_EQ(on_disk.size(), kBytes);
  for (std::uint8_t byte : on_disk) {
    REQUIRE(byte == 0xCC);
  }
}

GSB_TEST(cancel_queued_prefetches_releases_slots_and_keeps_working) {
  gsb_test::TempDir temp_dir("cancel_queue");

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 1u << 20;
  config.pinned_pool_slots = 12;
  config.pinned_slot_bytes = kBytes;
  config.lookahead_k = 2;
  config.io_read_delay = std::chrono::milliseconds(60);

  StorageManager manager(config);
  constexpr std::uint64_t kCount = 10;
  for (std::uint64_t id = 0; id < kCount; ++id) {
    REQUIRE(manager.register_shard_with_fill(id, kBytes, seed_byte(id)) ==
            Status::Ok);
  }

  for (std::uint64_t id = 0; id < kCount; ++id) {
    REQUIRE(manager.prefetch(id) == Status::Ok);
  }
  // Let the single worker start the first (slow) read; the other nine stay
  // queued with reserved slots.
  std::this_thread::sleep_for(std::chrono::milliseconds(15));

  const std::size_t cancelled = manager.cancel_pending_prefetches();
  REQUIRE_EQ(cancelled, static_cast<std::size_t>(kCount - 1));

  const Stats stats = manager.stats();
  REQUIRE(stats.cancelled_jobs >= static_cast<std::uint64_t>(kCount - 1));
  REQUIRE(manager.drain() == Status::Ok);
  REQUIRE(manager.check_invariants());

  const Snapshot after_cancel = manager.snapshot();
  REQUIRE(after_cancel.pinned_used_slots <= after_cancel.pinned_pool_slots);
  std::size_t on_nvme = 0;
  for (const ShardInfo& info : after_cancel.shards) {
    if (info.state == ShardState::OnNvme) {
      ++on_nvme;
      REQUIRE_EQ(info.pinned_slot, -1);
    }
  }
  REQUIRE(on_nvme >= kCount - 1);

  // The manager must still serve demand requests after the cancellation storm.
  ShardLease later = manager.acquire(5);
  REQUIRE(later.ok());
  REQUIRE(buffer_equals_fill(later, seed_byte(5)));
  later.release();

  ShardLease first = manager.acquire(0);
  REQUIRE(first.ok());
  REQUIRE(buffer_equals_fill(first, seed_byte(0)));
  first.release();

  REQUIRE(manager.flush_dirty() == Status::Ok);
  REQUIRE(manager.check_invariants());
}

GSB_TEST(cancel_prefetch_parked_at_pause_gate_settles_cleanly) {
  gsb_test::TempDir temp_dir("cancel_paused");

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 1u << 20;
  config.pinned_pool_slots = 6;
  config.pinned_slot_bytes = kBytes;
  config.io_read_delay = std::chrono::milliseconds(0);

  StorageManager manager(config);
  for (std::uint64_t id = 0; id < 4; ++id) {
    REQUIRE(manager.register_shard_with_fill(id, kBytes, seed_byte(id)) ==
            Status::Ok);
  }

  manager.pause_io();
  for (std::uint64_t id = 0; id < 4; ++id) {
    REQUIRE(manager.prefetch(id) == Status::Ok);
  }
  // The worker pops job 0 and parks at the pause gate; jobs 1..3 remain queued.
  wait_for_phase(manager, 0, JobPhase::Dequeued, 2000);
  const Snapshot parked_snapshot = manager.snapshot();
  const ShardInfo* parked_info = find_shard(parked_snapshot, 0);
  REQUIRE(parked_info != nullptr);
  REQUIRE(parked_info->active_job == JobPhase::Dequeued);

  const std::size_t cancelled = manager.cancel_pending_prefetches();
  REQUIRE_EQ(cancelled, 3u);

  manager.resume_io();
  REQUIRE(manager.drain() == Status::Ok);
  REQUIRE(manager.check_invariants());

  const Snapshot settled = manager.snapshot();
  REQUIRE_EQ(settled.pinned_used_slots, 0u);
  REQUIRE_EQ(settled.device_used_bytes, 0u);
  for (const ShardInfo& info : settled.shards) {
    REQUIRE(info.state == ShardState::OnNvme);
    REQUIRE_EQ(info.pinned_slot, -1);
  }

  ShardLease lease = manager.acquire(2);
  REQUIRE(lease.ok());
  REQUIRE(buffer_equals_fill(lease, seed_byte(2)));
  lease.release();
  REQUIRE(manager.flush_dirty() == Status::Ok);
  REQUIRE(manager.check_invariants());
}

GSB_TEST(shutdown_drains_jobs_and_is_idempotent) {
  gsb_test::TempDir temp_dir("shutdown_drain");

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 1u << 20;
  config.pinned_pool_slots = 8;
  config.pinned_slot_bytes = kBytes;
  config.io_read_delay = std::chrono::milliseconds(5);

  {
    StorageManager manager(config);
    for (std::uint64_t id = 0; id < 6; ++id) {
      REQUIRE(manager.register_shard_with_fill(id, kBytes, seed_byte(id)) ==
              Status::Ok);
    }
    for (std::uint64_t id = 0; id < 6; ++id) {
      REQUIRE(manager.prefetch(id) == Status::Ok);
    }

    manager.shutdown();
    REQUIRE(manager.stats().read_jobs_started == 6u);
    REQUIRE(manager.prefetch(0) == Status::Shutdown);
    ShardLease lease = manager.acquire(0);
    REQUIRE(!lease.ok());
    REQUIRE(lease.status() == Status::Shutdown);
    manager.shutdown();  // idempotent
    REQUIRE(manager.check_invariants());
  }
  // Destructor runs the drain/join path a second time safely.
}

GSB_MAIN()
