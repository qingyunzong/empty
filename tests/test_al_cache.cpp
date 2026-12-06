#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <set>
#include <thread>
#include <vector>

#include "drbdal/al_cache.hpp"
#include "drbdal/bitmap.hpp"
#include "drbdal/storage.hpp"
#include "drbdal/transaction_log.hpp"
#include "drbdal/types.hpp"
#include "drbdal/uuid.hpp"

namespace {

std::shared_ptr<drbdal::MemoryAlStorage> makeStorage(uint32_t ring_slots) {
    return std::make_shared<drbdal::MemoryAlStorage>(
        drbdal::alStorageSize(ring_slots));
}

std::unique_ptr<drbdal::AlLruCache> makeCache(
    uint32_t capacity, uint32_t ring_slots,
    std::shared_ptr<drbdal::AlTransactionLog>* out_log = nullptr) {
    auto storage = makeStorage(ring_slots);
    auto log = std::make_shared<drbdal::AlTransactionLog>(storage,
                                                          ring_slots);
    log->initialize();
    if (out_log != nullptr) {
        *out_log = log;
    }
    return std::make_unique<drbdal::AlLruCache>(capacity, log);
}

}  // namespace

TEST_CASE(al_cache_hit_does_not_append_transaction) {
    auto cache = makeCache(4u, 4u);
    drbdal::AcquireResult first = cache->tryAcquire(7u);
    CHECK_EQ(first.status, drbdal::AlStatus::Ok);
    CHECK_FALSE(first.cache_hit);
    CHECK_NE(first.sequence, 0u);

    drbdal::AcquireResult second = cache->tryAcquire(7u);
    CHECK_TRUE(second.cache_hit);
    CHECK_EQ(second.sequence, 0u);
    CHECK_EQ(cache->refCount(7u), 2u);
    cache->release(7u);
    cache->release(7u);
    CHECK_EQ(cache->refCount(7u), 0u);
}

TEST_CASE(al_cache_starved_when_all_slots_pinned) {
    auto cache = makeCache(3u, 8u);
    for (uint64_t extent = 1u; extent <= 3u; ++extent) {
        CHECK_EQ(cache->tryAcquire(extent).status, drbdal::AlStatus::Ok);
    }
    CHECK_EQ(cache->occupied(), 3u);
    CHECK_EQ(cache->pinnedCount(), 3u);

    drbdal::AcquireResult starved = cache->tryAcquire(99u);
    CHECK_EQ(starved.status, drbdal::AlStatus::Starved);

    cache->release(2u);
    drbdal::AcquireResult after_release = cache->tryAcquire(99u);
    CHECK_EQ(after_release.status, drbdal::AlStatus::Ok);
    CHECK_FALSE(cache->contains(2u));
    CHECK_TRUE(cache->contains(99u));
    cache->release(1u);
    cache->release(3u);
    cache->release(99u);
}

TEST_CASE(al_cache_pinned_extent_is_never_evicted) {
    auto cache = makeCache(3u, 16u);
    CHECK_EQ(cache->tryAcquire(1u).status, drbdal::AlStatus::Ok);
    CHECK_EQ(cache->tryAcquire(2u).status, drbdal::AlStatus::Ok);
    CHECK_EQ(cache->tryAcquire(3u).status, drbdal::AlStatus::Ok);
    CHECK_EQ(cache->tryAcquire(1u).status, drbdal::AlStatus::Ok);
    cache->release(2u);
    cache->release(3u);

    CHECK_EQ(cache->tryAcquire(4u).status, drbdal::AlStatus::Ok);
    CHECK_EQ(cache->tryAcquire(5u).status, drbdal::AlStatus::Ok);
    CHECK_TRUE(cache->contains(1u));
    CHECK_FALSE(cache->contains(2u));
    CHECK_FALSE(cache->contains(3u));
    CHECK_EQ(cache->refCount(1u), 2u);
    cache->release(1u);
    cache->release(1u);
    cache->release(4u);
    cache->release(5u);
}

TEST_CASE(al_cache_blocking_acquire_waits_for_release) {
    auto cache = makeCache(2u, 8u);
    CHECK_EQ(cache->tryAcquire(1u).status, drbdal::AlStatus::Ok);
    CHECK_EQ(cache->tryAcquire(2u).status, drbdal::AlStatus::Ok);

    std::atomic<bool> got_slot{false};
    std::thread waiter([&] {
        drbdal::AcquireResult result = cache->acquire(3u);
        CHECK_EQ(result.status, drbdal::AlStatus::Ok);
        got_slot.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_FALSE(got_slot.load());
    cache->release(1u);
    waiter.join();
    CHECK_TRUE(got_slot.load());
    CHECK_TRUE(cache->contains(3u));
    cache->release(2u);
    cache->release(3u);
}

TEST_CASE(al_cache_concurrent_refcounts_stay_balanced) {
    auto cache = makeCache(8u, 64u);
    constexpr uint32_t kThreads = 8u;
    constexpr uint32_t kIterations = 200u;
    std::vector<std::thread> threads;
    std::atomic<uint32_t> starvations{0};

    for (uint32_t t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (uint32_t i = 0; i < kIterations; ++i) {
                const uint64_t extent =
                    static_cast<uint64_t>((t * 31u + i) % 24u);
                drbdal::AcquireResult result;
                do {
                    result = cache->tryAcquire(extent);
                    if (result.status == drbdal::AlStatus::Starved) {
                        ++starvations;
                        std::this_thread::yield();
                    }
                } while (result.status != drbdal::AlStatus::Ok);
                cache->release(extent);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK_EQ(cache->pinnedCount(), 0u);
    CHECK_LE(cache->occupied(), 8u);
    (void)starvations;
}

TEST_CASE(al_cache_crash_replay_marks_all_inflight_extents) {
    const uint32_t capacity = 4u;
    std::shared_ptr<drbdal::AlTransactionLog> log;
    auto cache = makeCache(capacity, 64u, &log);

    for (uint64_t extent = 1u; extent <= 4u; ++extent) {
        CHECK_EQ(cache->tryAcquire(extent).status, drbdal::AlStatus::Ok);
    }
    for (uint64_t extent = 5u; extent <= 8u; ++extent) {
        cache->release(extent - 4u);
        CHECK_EQ(cache->tryAcquire(extent).status, drbdal::AlStatus::Ok);
    }
    for (uint64_t extent : {5u, 6u, 7u, 8u}) {
        CHECK_EQ(cache->tryAcquire(extent).status, drbdal::AlStatus::Ok);
    }
    const std::vector<drbdal::ExtentId> inflight = cache->activeExtents();
    CHECK_EQ(inflight.size(), capacity);

    const uint64_t device_blocks = 16u * drbdal::kExtentBlocks;
    drbdal::OutOfSyncBitmap bitmap(device_blocks);
    auto recovered_cache =
        std::make_unique<drbdal::AlLruCache>(capacity, log);
    log->open();
    drbdal::RecoveryResult result = recovered_cache->recoverAndMark(bitmap);

    CHECK_EQ(result.active_extents.size(), capacity);
    for (drbdal::ExtentId extent : inflight) {
        CHECK_TRUE(drbdal::containsUuid(result.active_extents, extent));
    }

    // Every 4 KiB block of every active extent must be marked dirty.
    uint64_t expected_dirty = 0u;
    for (drbdal::ExtentId extent : result.active_extents) {
        for (uint32_t j = 0; j < drbdal::kExtentBlocks; ++j) {
            const uint64_t block =
                extent * static_cast<uint64_t>(drbdal::kExtentBlocks) + j;
            CHECK_TRUE(bitmap.isDirty(block));
        }
        expected_dirty += drbdal::kExtentBlocks;
    }
    CHECK_EQ(bitmap.dirtyCount(), expected_dirty);

    // Blocks outside the recovered active extents stay clean.
    CHECK_FALSE(bitmap.isDirty(0u));
    const uint64_t last_block = device_blocks - 1u;
    CHECK_FALSE(bitmap.isDirty(last_block));

    // Restored cache mapping agrees with the replayed slot mappings.
    const std::vector<drbdal::SlotExtent> restored =
        recovered_cache->slotMappings();
    CHECK_EQ(restored.size(), result.slot_mappings.size());
    for (std::size_t i = 0; i < restored.size(); ++i) {
        CHECK_EQ(restored[i].slot, result.slot_mappings[i].slot);
        CHECK_EQ(restored[i].extent, result.slot_mappings[i].extent);
    }
    CHECK_EQ(recovered_cache->pinnedCount(), 0u);
}

TEST_CASE(al_cache_recovery_rejects_mapping_over_capacity) {
    auto storage = makeStorage(8u);
    auto log = std::make_shared<drbdal::AlTransactionLog>(storage, 8u);
    log->initialize();
    log->append(0u, 1u, drbdal::kInvalidExtent);
    log->append(1u, 2u, drbdal::kInvalidExtent);

    drbdal::AlLruCache small_cache(1u, log);
    log->open();
    drbdal::OutOfSyncBitmap bitmap(8u * drbdal::kExtentBlocks);
    CHECK_THROWS(small_cache.recoverAndMark(bitmap), drbdal::AlError);
}
