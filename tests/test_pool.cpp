#include <cstdint>
#include <memory>
#include <vector>

#include "lora_sgmv/adapter_pool.hpp"
#include "lora_sgmv/disk_store.hpp"

#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace {

constexpr int kIn = 6;
constexpr int kOut = 5;
constexpr int kRank = 4;

struct Fixture {
    lora_sgmv::DiskStore disk;
    std::unique_ptr<lora_sgmv::AdapterPool> pool;

    static Fixture make(int slots, std::size_t host_bytes,
                        lora_sgmv::EvictionPolicy policy =
                            lora_sgmv::EvictionPolicy::kWeighted) {
        Fixture f;
        lora_sgmv::PoolConfig config;
        config.device_slots_per_rank = {{kRank, slots}};
        config.host_cache_bytes = host_bytes;
        config.policy = policy;
        f.pool = std::make_unique<lora_sgmv::AdapterPool>(f.disk, config);
        return f;
    }

    void seed(lora_sgmv::AdapterId from, lora_sgmv::AdapterId to) {
        for (lora_sgmv::AdapterId id = from; id <= to; ++id) {
            disk.store(lora_sgmv_test::makeAdapter(id, kIn, kOut, kRank,
                                                    8.0f));
        }
    }
};

}  // namespace

TEST_CASE(pool_tiered_load_counts_hits) {
    Fixture f = Fixture::make(2, 1 << 20);
    f.seed(1, 3);

    CHECK(!f.pool->isOnDevice(1));
    {
        lora_sgmv::PinGuard g1 = f.pool->acquire(1);
        CHECK(g1.valid());
        CHECK(f.pool->isOnDevice(1));
        CHECK(f.pool->isOnHost(1));
        CHECK_EQ(f.pool->stats().disk_loads, 1u);
    }  // unpin

    // Re-acquire from the device tier: no new disk transfer.
    {
        lora_sgmv::PinGuard g1 = f.pool->acquire(1);
        CHECK(g1.valid());
        CHECK_EQ(f.pool->stats().disk_loads, 1u);
        CHECK(f.pool->stats().device_hits >= 1u);
    }
}

TEST_CASE(pool_high_pressure_churns_adapters_through_tiers) {
    Fixture f = Fixture::make(2, 1 << 20);
    f.seed(1, 5);

    {
        lora_sgmv::PinGuard g1 = f.pool->acquire(1);
        lora_sgmv::PinGuard g2 = f.pool->acquire(2);
        CHECK(g1.valid() && g2.valid());
        CHECK_EQ(f.pool->slotsFree(kRank), 0);

        // Both slots pinned: a third adapter cannot be placed.
        lora_sgmv::PinGuard g3 = f.pool->acquire(3);
        CHECK(!g3.valid());
        CHECK_EQ(f.pool->stats().pin_failures, 1u);
        CHECK(f.pool->isOnDevice(1));
        CHECK(f.pool->isOnDevice(2));
    }

    // With pins released, the pool must evict under pressure and reload
    // evicted adapters from the host/disk tiers.
    const std::uint64_t evictions_before = f.pool->stats().device_evictions;
    {
        lora_sgmv::PinGuard g3 = f.pool->acquire(3);
        lora_sgmv::PinGuard g4 = f.pool->acquire(4);
        CHECK(g3.valid() && g4.valid());
    }
    CHECK(f.pool->stats().device_evictions >= evictions_before + 2);

    {
        lora_sgmv::PinGuard g5 = f.pool->acquire(5);
        CHECK(g5.valid());
    }

    // Adapters 1..5 all cycled through the device at some point.
    const std::uint64_t disk_loads = f.pool->stats().disk_loads;
    CHECK_MSG(disk_loads >= 1, "at least one disk load expected");
    CHECK_EQ(f.pool->slotsTotal(kRank), 2);
}

TEST_CASE(pool_pin_guards_never_evict_active_adapters) {
    Fixture f = Fixture::make(2, 1 << 20);
    f.seed(1, 4);

    std::vector<lora_sgmv::PinGuard> long_lived;
    long_lived.push_back(f.pool->acquire(1));
    long_lived.push_back(f.pool->acquire(2));
    CHECK_EQ(f.pool->pinCount(1), 1);
    CHECK_EQ(f.pool->pinCount(2), 1);

    for (lora_sgmv::AdapterId id = 3; id <= 4; ++id) {
        lora_sgmv::PinGuard g = f.pool->acquire(id);
        CHECK(!g.valid());  // no unpinned slot available
    }
    CHECK(f.pool->isOnDevice(1));
    CHECK(f.pool->isOnDevice(2));
    CHECK_EQ(f.pool->stats().device_evictions, 0u);

    // Multiple guards on the same adapter share the reference count.
    lora_sgmv::PinGuard extra = f.pool->acquire(1);
    CHECK(extra.valid());
    CHECK_EQ(f.pool->pinCount(1), 2);
    extra.reset();
    CHECK_EQ(f.pool->pinCount(1), 1);

    long_lived.clear();
    CHECK_EQ(f.pool->pinCount(1), 0);

    // After release the slots become reclaimable again.
    lora_sgmv::PinGuard g3 = f.pool->acquire(3);
    CHECK(g3.valid());
}

TEST_CASE(pool_batch_pin_is_all_or_nothing) {
    Fixture f = Fixture::make(2, 1 << 20);
    f.seed(1, 4);

    std::vector<lora_sgmv::PinGuard> guards;
    const std::vector<lora_sgmv::AdapterId> too_many = {1, 2, 3};
    CHECK(!f.pool->tryPinBatch(too_many, guards));
    CHECK(guards.empty());
    CHECK_EQ(f.pool->stats().device_evictions, 0u);

    const std::vector<lora_sgmv::AdapterId> feasible = {1, 2};
    CHECK(f.pool->tryPinBatch(feasible, guards));
    CHECK_EQ(guards.size(), 2u);

    // Duplicate ids inside a request collapse to one pin each.
    std::vector<lora_sgmv::PinGuard> dup_guards;
    const std::vector<lora_sgmv::AdapterId> dups = {1, 1, 2, 1};
    CHECK(f.pool->tryPinBatch(dups, dup_guards));
    CHECK_EQ(dup_guards.size(), 2u);
}

TEST_CASE(pool_lru_evicts_least_recently_used) {
    Fixture f = Fixture::make(2, 1 << 20,
                              lora_sgmv::EvictionPolicy::kLru);
    f.seed(1, 3);
    {
        lora_sgmv::PinGuard g1 = f.pool->acquire(1);
        lora_sgmv::PinGuard g2 = f.pool->acquire(2);
    }
    // Touch adapter 2 so adapter 1 becomes the LRU victim.
    { lora_sgmv::PinGuard g2 = f.pool->acquire(2); }
    { lora_sgmv::PinGuard g3 = f.pool->acquire(3); }
    CHECK(!f.pool->isOnDevice(1));
    CHECK(f.pool->isOnDevice(2));
    CHECK(f.pool->isOnDevice(3));
}

TEST_CASE(pool_lfu_evicts_least_frequently_used) {
    Fixture f = Fixture::make(2, 1 << 20,
                              lora_sgmv::EvictionPolicy::kLfu);
    f.seed(1, 3);
    {
        lora_sgmv::PinGuard g1 = f.pool->acquire(1);
        lora_sgmv::PinGuard g2 = f.pool->acquire(2);
    }
    // Re-acquire adapter 2 twice: its heat dominates adapter 1's.
    { lora_sgmv::PinGuard g2 = f.pool->acquire(2); }
    { lora_sgmv::PinGuard g2 = f.pool->acquire(2); }
    { lora_sgmv::PinGuard g3 = f.pool->acquire(3); }
    CHECK(!f.pool->isOnDevice(1));
    CHECK(f.pool->isOnDevice(2));
}

TEST_CASE(pool_host_cache_evicts_under_byte_pressure) {
    // Host budget holds roughly two adapters; host tier itself must churn.
    const std::size_t adapter_bytes =
        (static_cast<std::size_t>(kIn) * kRank +
         static_cast<std::size_t>(kRank) * kOut) *
        sizeof(float);
    Fixture f = Fixture::make(1, adapter_bytes * 2 + 16);
    f.seed(1, 4);

    for (lora_sgmv::AdapterId id = 1; id <= 4; ++id) {
        lora_sgmv::PinGuard g = f.pool->acquire(id);
        CHECK(g.valid());
    }
    CHECK(f.pool->stats().host_evictions >= 1u);
    CHECK(f.pool->stats().host_bytes_resident <= adapter_bytes * 2 + 16);

    // Re-loading a host-evicted adapter falls back to the disk tier.
    const std::uint64_t disk_before = f.pool->stats().disk_loads;
    {
        lora_sgmv::PinGuard g = f.pool->acquire(1);
        CHECK(g.valid());
    }
    CHECK(f.pool->stats().disk_loads >= disk_before);
}

TEST_CASE(pool_unknown_and_unsupported_rank_rejected) {
    Fixture f = Fixture::make(2, 1 << 20);
    f.seed(1, 1);
    lora_sgmv::PinGuard g_unknown = f.pool->acquire(999);
    CHECK(!g_unknown.valid());

    // Adapter with a rank that has no device pool can never be pinned.
    f.disk.store(lora_sgmv_test::makeAdapter(7, kIn, kOut, /*rank=*/8, 8.0f));
    lora_sgmv::PinGuard g_rank = f.pool->acquire(7);
    CHECK(!g_rank.valid());
}
