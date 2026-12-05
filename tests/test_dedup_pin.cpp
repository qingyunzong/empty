// Verifies reference-counted Pin locks and deduplication for weight sharing
// (tied embedding) and overlapping lookahead windows:
//  - two concurrent prefetch requests for the same shard start exactly one I/O;
//  - a shard referenced twice by an execution sequence (tied weights) is read
//    from NVMe once and reused from the resident device copy;
//  - nested leases share the same device buffer and keep the shard pinned
//    against eviction until the last reference is released.

#include "gsb_test.hpp"
#include "test_helpers.hpp"

#include <chrono>
#include <vector>

using namespace gsb::storage;
using namespace gsb_test_helpers;

namespace {
constexpr std::size_t kBytes = 4096;
}  // namespace

GSB_TEST(inflight_prefetch_coalesces_single_io) {
  gsb_test::TempDir temp_dir("dedup_inflight");

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 64u * 1024u;
  config.pinned_pool_slots = 8;
  config.pinned_slot_bytes = kBytes;
  config.lookahead_k = 2;
  config.io_read_delay = std::chrono::milliseconds(80);

  StorageManager manager(config);
  constexpr std::uint64_t kTied = 42;
  REQUIRE(manager.register_shard_with_fill(kTied, kBytes, 0x5A) == Status::Ok);

  REQUIRE(manager.prefetch(kTied) == Status::Ok);
  REQUIRE(manager.prefetch(kTied) == Status::Ok);

  const Snapshot mid = manager.snapshot();
  const ShardInfo* mid_info = find_shard(mid, kTied);
  REQUIRE(mid_info != nullptr);
  REQUIRE(mid_info->state == ShardState::Prefetching);

  REQUIRE(manager.drain() == Status::Ok);

  const Snapshot done = manager.snapshot();
  const ShardInfo* done_info = find_shard(done, kTied);
  REQUIRE(done_info != nullptr);
  REQUIRE(done_info->state == ShardState::InPinned);
  REQUIRE_EQ(done_info->read_io_count, 1u);

  const Stats stats = manager.stats();
  REQUIRE(stats.dedup_reuses >= 1u);
  REQUIRE_EQ(stats.read_jobs_started, 1u);

  {
    ShardLease first = manager.acquire(kTied);
    REQUIRE(first.ok());
    REQUIRE(buffer_equals_fill(first, 0x5A));

    const Snapshot pinned_once = manager.snapshot();
    const ShardInfo* info_once = find_shard(pinned_once, kTied);
    REQUIRE(info_once != nullptr);
    REQUIRE_EQ(info_once->pin_count, 1);
    REQUIRE(info_once->state == ShardState::OnDevice);

    ShardLease second = manager.acquire(kTied);
    REQUIRE(second.ok());
    REQUIRE(second.data() == first.data());

    const Snapshot pinned_twice = manager.snapshot();
    const ShardInfo* info_twice = find_shard(pinned_twice, kTied);
    REQUIRE(info_twice != nullptr);
    REQUIRE_EQ(info_twice->pin_count, 2);

    second.release();
    const Snapshot pinned_one = manager.snapshot();
    const ShardInfo* info_after = find_shard(pinned_one, kTied);
    REQUIRE(info_after != nullptr);
    REQUIRE_EQ(info_after->pin_count, 1);

    // A pinned shard must be protected from eviction.
    REQUIRE(manager.evict(kTied) == Status::Busy);
    const Snapshot still = manager.snapshot();
    const ShardInfo* still_info = find_shard(still, kTied);
    REQUIRE(still_info != nullptr);
    REQUIRE(still_info->state == ShardState::OnDevice);

    first.release();
  }

  const Snapshot unpinned = manager.snapshot();
  const ShardInfo* unpinned_info = find_shard(unpinned, kTied);
  REQUIRE(unpinned_info != nullptr);
  REQUIRE_EQ(unpinned_info->pin_count, 0);

  REQUIRE(manager.evict(kTied) == Status::Ok);
  const Snapshot evicted = manager.snapshot();
  const ShardInfo* evicted_info = find_shard(evicted, kTied);
  REQUIRE(evicted_info != nullptr);
  REQUIRE(evicted_info->state == ShardState::OnNvme);
  REQUIRE_EQ(evicted_info->pinned_slot, -1);
  REQUIRE(manager.check_invariants());
}

GSB_TEST(tied_embedding_reuse_across_sequence) {
  gsb_test::TempDir temp_dir("dedup_tied");

  StorageConfig config;
  config.nvme_dir = (temp_dir.path / "nvme").string();
  config.device_budget_bytes = 128u * 1024u;
  config.pinned_pool_slots = 8;
  config.pinned_slot_bytes = kBytes;
  config.lookahead_k = 2;
  config.io_read_delay = std::chrono::milliseconds(4);

  StorageManager manager(config);
  const std::vector<std::uint64_t> sequence = {10, 42, 11, 42, 12};
  const std::vector<std::uint64_t> ids = {10, 11, 12, 42};
  for (std::uint64_t id : ids) {
    REQUIRE(manager.register_shard_with_fill(id, kBytes, seed_byte(id)) ==
            Status::Ok);
  }

  // Step 0: window prefetches seq[1..2] = tied-42 and layer-11.
  REQUIRE_EQ(manager.lookahead(sequence, 0), 2u);

  {
    ShardLease layer10 = manager.acquire(10);
    REQUIRE(layer10.ok());
    REQUIRE(buffer_equals_fill(layer10, seed_byte(10)));
    layer10.release();
  }

  // Step 1: window overlaps the already-issued tied prefetch (dedup).
  manager.lookahead(sequence, 1);

  ShardLease tied_first = manager.acquire(42);
  REQUIRE(tied_first.ok());
  REQUIRE(buffer_equals_fill(tied_first, seed_byte(42)));
  const std::uint8_t* tied_pointer = tied_first.data();
  {
    const Snapshot snap = manager.snapshot();
    const ShardInfo* info = find_shard(snap, 42);
    REQUIRE(info != nullptr);
    REQUIRE_EQ(info->pin_count, 1);
  }

  // Step 2/3: the tied weight is visited again (output embedding / recompute)
  // while the first lease still holds a pin.
  manager.lookahead(sequence, 2);
  {
    ShardLease layer11 = manager.acquire(11);
    REQUIRE(layer11.ok());
    REQUIRE(buffer_equals_fill(layer11, seed_byte(11)));
    layer11.release();
  }

  manager.lookahead(sequence, 3);
  ShardLease tied_second = manager.acquire(42);
  REQUIRE(tied_second.ok());
  REQUIRE(tied_second.data() == tied_pointer);
  {
    const Snapshot snap = manager.snapshot();
    const ShardInfo* info = find_shard(snap, 42);
    REQUIRE(info != nullptr);
    REQUIRE_EQ(info->pin_count, 2);
    REQUIRE_EQ(info->read_io_count, 1u);
  }
  tied_second.release();
  {
    const Snapshot snap = manager.snapshot();
    const ShardInfo* info = find_shard(snap, 42);
    REQUIRE(info != nullptr);
    REQUIRE_EQ(info->pin_count, 1);
  }

  // Step 4: last layer.
  manager.lookahead(sequence, 4);
  {
    ShardLease layer12 = manager.acquire(12);
    REQUIRE(layer12.ok());
    REQUIRE(buffer_equals_fill(layer12, seed_byte(12)));
    layer12.release();
  }

  tied_first.release();
  REQUIRE(manager.drain() == Status::Ok);

  const Snapshot final_snapshot = manager.snapshot();
  const ShardInfo* tied_info = find_shard(final_snapshot, 42);
  REQUIRE(tied_info != nullptr);
  REQUIRE_EQ(tied_info->read_io_count, 1u);
  REQUIRE(tied_info->state == ShardState::OnDevice ||
          tied_info->state == ShardState::InPinned);

  const Stats stats = manager.stats();
  REQUIRE(stats.dedup_reuses >= 1u);
  REQUIRE(manager.check_invariants());
}

GSB_MAIN()
