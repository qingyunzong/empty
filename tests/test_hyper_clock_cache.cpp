#include "hyper_clock_cache/hyper_clock_cache.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using hcc::CacheOptions;
using hcc::ClockMeta;
using hcc::HyperClockCache;
using hcc::InsertStatus;

#define HCC_CHECK(condition)                                                                  \
    do {                                                                                     \
        if (!(condition)) {                                                                 \
            std::fprintf(stderr, "HCC check failed at %s:%d: %s\n", __FILE__, __LINE__,      \
                         #condition);                                                         \
            std::abort();                                                                    \
        }                                                                                    \
    } while (0)

#define HCC_CHECK_EQ(actual, expected)                                                       \
    do {                                                                                     \
        const auto hcc_actual = (actual);                                                    \
        const auto hcc_expected = (expected);                                                \
        if (!(hcc_actual == hcc_expected)) {                                                  \
            std::fprintf(stderr, "HCC equality failed at %s:%d: %s != %s\n", __FILE__,       \
                         __LINE__, #actual, #expected);                                     \
            std::abort();                                                                    \
        }                                                                                    \
    } while (0)

size_t EnvironmentSize(const char* name, size_t fallback) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || raw[0] == '\0') {
        return fallback;
    }
    char* end = nullptr;
    const unsigned long long value = std::strtoull(raw, &end, 10);
    if (end == raw || (end != nullptr && *end != '\0')) {
        return fallback;
    }
    return static_cast<size_t>(value);
}

struct BlockTracker {
    std::atomic<size_t> live{0};
    std::atomic<uint64_t> created{0};
    std::atomic<uint64_t> destroyed{0};
    std::atomic<uint64_t> eviction_callbacks{0};
};

struct Block {
    uint64_t id;
    std::shared_ptr<BlockTracker> tracker;

    Block(uint64_t block_id, std::shared_ptr<BlockTracker> block_tracker)
        : id(block_id), tracker(std::move(block_tracker)) {
        tracker->created.fetch_add(1, std::memory_order_relaxed);
        tracker->live.fetch_add(1, std::memory_order_acq_rel);
    }

    ~Block() {
        tracker->live.fetch_sub(1, std::memory_order_acq_rel);
        tracker->destroyed.fetch_add(1, std::memory_order_relaxed);
    }

    Block(const Block&) = delete;
    Block& operator=(const Block&) = delete;
    Block(Block&&) = delete;
    Block& operator=(Block&&) = delete;
};

void TestMetadataLayout() {
    constexpr uint64_t word = ClockMeta::Pack(
        ClockMeta::kOccupied, ClockMeta::kMaxRefcount,
        ClockMeta::kMaxHitCount, ClockMeta::kMaxDisplacement);
    constexpr ClockMeta::View view = ClockMeta::Decode(word);

    static_assert(view.state == ClockMeta::kOccupied, "state layout");
    static_assert(view.refcount == ClockMeta::kMaxRefcount, "refcount layout");
    static_assert(view.hit_count == ClockMeta::kMaxHitCount, "hit layout");
    static_assert(view.displacement == ClockMeta::kMaxDisplacement,
                  "displacement layout");

    const uint64_t mixed = ClockMeta::Pack(ClockMeta::kEvicted, 17U, 23U, 991U);
    const ClockMeta::View decoded = ClockMeta::Decode(mixed);
    HCC_CHECK_EQ(static_cast<unsigned>(decoded.state),
                 static_cast<unsigned>(ClockMeta::kEvicted));
    HCC_CHECK_EQ(decoded.refcount, 17U);
    HCC_CHECK_EQ(decoded.hit_count, 23U);
    HCC_CHECK_EQ(decoded.displacement, 991U);
}

void TestBasicLookupDuplicateAndRelease() {
    std::atomic<uint64_t> callbacks{0};
    CacheOptions<uint64_t, uint64_t> options;
    options.capacity_bytes = 4096;
    options.table_slots = 64;
    options.on_evict = [&callbacks](uint64_t, uint64_t, size_t) {
        callbacks.fetch_add(1, std::memory_order_relaxed);
    };

    HyperClockCache<uint64_t, uint64_t> cache(options);

    auto inserted = cache.Insert(42, 7, 10);
    HCC_CHECK_EQ(inserted.status, InsertStatus::kInserted);
    HCC_CHECK(inserted.handle.Valid());
    HCC_CHECK_EQ(inserted.handle.key(), 42U);
    HCC_CHECK_EQ(inserted.handle.value(), 7U);
    inserted.handle.Release();

    HCC_CHECK(!cache.Lookup(999).has_value());

    auto hit = cache.Lookup(42);
    HCC_CHECK(hit.has_value());
    HCC_CHECK_EQ(hit->key(), 42U);
    HCC_CHECK_EQ(hit->value(), 7U);
    HCC_CHECK_EQ(hit->charge(), 10U);
    cache.Release(*hit);

    auto duplicate = cache.Insert(42, 8, 10);
    HCC_CHECK_EQ(duplicate.status, InsertStatus::kDuplicate);
    HCC_CHECK(duplicate.handle.Valid());
    HCC_CHECK_EQ(duplicate.handle.value(), 7U);
    duplicate.handle.Release();

    HCC_CHECK(cache.Erase(42));
    cache.Drain();
    HCC_CHECK_EQ(callbacks.load(), 1U);
    HCC_CHECK(!cache.Lookup(42).has_value());
    HCC_CHECK_EQ(cache.outstanding_handles(), 0U);
}

void TestZombieReleaseInvokesCallbackAndBilling() {
    std::atomic<uint64_t> callbacks{0};
    CacheOptions<uint64_t, uint64_t> options;
    options.capacity_bytes = 1024;
    options.table_slots = 32;
    options.on_evict = [&callbacks](uint64_t key, uint64_t value, size_t charge) {
        HCC_CHECK_EQ(key, 1U);
        HCC_CHECK_EQ(value, 10U);
        HCC_CHECK_EQ(charge, 100U);
        callbacks.fetch_add(1, std::memory_order_relaxed);
    };

    HyperClockCache<uint64_t, uint64_t> cache(options);
    auto inserted = cache.Insert(1, 10, 100);
    HCC_CHECK_EQ(inserted.status, InsertStatus::kInserted);
    inserted.handle.Release();

    auto pinned = cache.Lookup(1);
    HCC_CHECK(pinned.has_value());
    HCC_CHECK(cache.Erase(1));

    HCC_CHECK(!cache.Lookup(1).has_value());
    HCC_CHECK_EQ(cache.charged_bytes(), 100U);
    HCC_CHECK_EQ(cache.live_entries(), 0U);
    HCC_CHECK_EQ(callbacks.load(), 0U);

    cache.Release(*pinned);
    HCC_CHECK_EQ(cache.charged_bytes(), 0U);
    HCC_CHECK_EQ(callbacks.load(), 1U);
    HCC_CHECK_EQ(cache.outstanding_handles(), 0U);
    cache.Drain();
}

void TestConcurrentSameKeyDeduplication() {
    CacheOptions<uint64_t, uint64_t> options;
    options.capacity_bytes = 4096;
    options.table_slots = 64;

    HyperClockCache<uint64_t, uint64_t> cache(options);
    constexpr unsigned thread_count = 16;
    std::atomic<unsigned> inserted_count{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    threads.reserve(thread_count);

    for (unsigned thread_index = 0; thread_index < thread_count; ++thread_index) {
        threads.emplace_back([&, thread_index]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            auto result = cache.Insert(
                777, static_cast<uint64_t>(thread_index) + 1U, 1);
            HCC_CHECK(result.status == InsertStatus::kInserted ||
                      result.status == InsertStatus::kDuplicate);
            if (result.status == InsertStatus::kInserted) {
                inserted_count.fetch_add(1, std::memory_order_relaxed);
            }
            HCC_CHECK(result.handle.Valid());
            result.handle.Release();
        });
    }

    start.store(true, std::memory_order_release);
    for (std::thread& thread : threads) {
        thread.join();
    }

    HCC_CHECK_EQ(inserted_count.load(), 1U);
    const std::vector<uint64_t> keys = cache.DebugKeys();
    HCC_CHECK_EQ(keys.size(), 1U);
    HCC_CHECK_EQ(keys[0], 777U);

    auto handle = cache.Lookup(777);
    HCC_CHECK(handle.has_value());
    HCC_CHECK(handle->value() >= 1U);
    HCC_CHECK(handle->value() <= static_cast<uint64_t>(thread_count));
    cache.Release(*handle);

    const hcc::CacheDebugReport report = cache.DebugVerify();
    HCC_CHECK(report.ok);
    HCC_CHECK_EQ(cache.outstanding_handles(), 0U);
}

void TestClockEvictionAndProbeChains() {
    CacheOptions<uint64_t, uint64_t> options;
    options.capacity_bytes = 100000;
    options.table_slots = 32;
    options.max_load_percent = 50;
    options.hit_saturation = 1;
    options.clock_rounds = 16;

    HyperClockCache<uint64_t, uint64_t> cache(options);
    for (uint64_t key = 0; key < 64; ++key) {
        auto result = cache.Insert(key, key * 10U, 1);
        HCC_CHECK_EQ(result.status, InsertStatus::kInserted);
        result.handle.Release();
    }

    cache.Drain();
    HCC_CHECK(cache.eviction_count() > 0);

    const auto report = cache.DebugVerify();
    if (!report.ok) {
        for (const std::string& error : report.errors) {
            std::fprintf(stderr, "probe chain error: %s\n", error.c_str());
        }
    }
    HCC_CHECK(report.ok);

    const std::vector<uint64_t> keys = cache.DebugKeys();
    HCC_CHECK(!keys.empty());
    for (uint64_t key : keys) {
        auto handle = cache.Lookup(key);
        HCC_CHECK(handle.has_value());
        HCC_CHECK_EQ(handle->key(), key);
        HCC_CHECK_EQ(handle->value(), key * 10U);
        handle->Release();
    }

    cache.Drain();
    HCC_CHECK_EQ(cache.outstanding_handles(), 0U);
}

void TestPinnedEntriesSurviveClock() {
    CacheOptions<uint64_t, uint64_t> options;
    options.capacity_bytes = 300;
    options.table_slots = 32;
    options.max_load_percent = 100;
    options.hit_saturation = 1;
    options.clock_rounds = 8;

    HyperClockCache<uint64_t, uint64_t> cache(options);
    for (uint64_t key = 0; key < 3; ++key) {
        auto result = cache.Insert(key, key * 10U, 100);
        HCC_CHECK_EQ(result.status, InsertStatus::kInserted);
        result.handle.Release();
    }

    auto pinned_zero = cache.Lookup(0);
    HCC_CHECK(pinned_zero.has_value());

    auto inserted_fourth = cache.Insert(3, 30, 100);
    HCC_CHECK_EQ(inserted_fourth.status, InsertStatus::kInserted);
    inserted_fourth.handle.Release();
    cache.Drain();

    HCC_CHECK_EQ(pinned_zero->value(), 0U);
    auto again = cache.Lookup(0);
    HCC_CHECK(again.has_value());
    HCC_CHECK_EQ(again->value(), 0U);
    again->Release();
    pinned_zero->Release();

    HCC_CHECK_EQ(cache.outstanding_handles(), 0U);
    const auto report = cache.DebugVerify();
    HCC_CHECK(report.ok);
}

void TestStrictCapacityAllPinnedRejects() {
    std::atomic<uint64_t> callbacks{0};
    CacheOptions<uint64_t, uint64_t> options;
    options.capacity_bytes = 1000;
    options.table_slots = 64;
    options.max_load_percent = 100;
    options.hit_saturation = 8;
    options.clock_rounds = 32;
    options.strict_capacity_limit = true;
    options.on_evict = [&callbacks](uint64_t, uint64_t, size_t) {
        callbacks.fetch_add(1, std::memory_order_relaxed);
    };

    using Cache = HyperClockCache<uint64_t, uint64_t>;
    Cache cache(options);
    std::vector<Cache::Handle> pinned;
    pinned.reserve(10);

    for (uint64_t key = 0; key < 10; ++key) {
        auto inserted = cache.Insert(key, 1000U + key, 100);
        HCC_CHECK_EQ(inserted.status, InsertStatus::kInserted);
        inserted.handle.Release();

        auto handle = cache.Lookup(key);
        HCC_CHECK(handle.has_value());
        HCC_CHECK_EQ(handle->value(), 1000U + key);
        pinned.push_back(std::move(*handle));
    }

    HCC_CHECK_EQ(cache.charged_bytes(), 1000U);
    HCC_CHECK_EQ(cache.live_entries(), 10U);
    HCC_CHECK_EQ(cache.outstanding_handles(), 10U);

    auto rejected = cache.Insert(100, 1, 100);
    HCC_CHECK_EQ(rejected.status, InsertStatus::kCapacityExceeded);
    HCC_CHECK(!rejected.handle.Valid());
    HCC_CHECK_EQ(cache.charged_bytes(), 1000U);
    HCC_CHECK_EQ(cache.live_entries(), 10U);
    HCC_CHECK_EQ(cache.outstanding_handles(), 10U);

    auto duplicate = cache.Insert(0, 999, 100);
    HCC_CHECK_EQ(duplicate.status, InsertStatus::kDuplicate);
    HCC_CHECK(duplicate.handle.Valid());
    duplicate.handle.Release();
    HCC_CHECK_EQ(cache.outstanding_handles(), 10U);

    pinned.clear();
    HCC_CHECK_EQ(cache.outstanding_handles(), 0U);
    cache.Drain();

    auto accepted = cache.Insert(100, 1, 100);
    HCC_CHECK_EQ(accepted.status, InsertStatus::kInserted);
    accepted.handle.Release();
    cache.Drain();

    HCC_CHECK(cache.eviction_count() > 0);
    HCC_CHECK(callbacks.load() > 0);
    HCC_CHECK_EQ(cache.outstanding_handles(), 0U);
    HCC_CHECK(cache.DebugVerify().ok);
}

void RunConcurrentStress() {
    const size_t seconds = EnvironmentSize("HCC_STRESS_SECONDS", 1);
    const size_t configured_threads =
        EnvironmentSize("HCC_THREADS",
                       std::min<size_t>(8, std::max<size_t>(4,
                           std::thread::hardware_concurrency())));
    const unsigned thread_count = static_cast<unsigned>(
        std::max<size_t>(1, configured_threads));
    const size_t key_count = std::max<size_t>(
        16, EnvironmentSize("HCC_KEYS", 128));
    const size_t block_charge = 64;

    auto tracker = std::make_shared<BlockTracker>();
    CacheOptions<uint64_t, std::shared_ptr<Block>> options;
    options.capacity_bytes = (key_count * block_charge) / 4ULL;
    options.table_slots = 256;
    options.max_load_percent = 90;
    options.hit_saturation = 4;
    options.clock_rounds = 12;
    options.strict_capacity_limit = false;
    options.on_evict = [tracker](const uint64_t&,
                                 const std::shared_ptr<Block>&,
                                 size_t) {
        tracker->eviction_callbacks.fetch_add(1, std::memory_order_relaxed);
    };

    auto cache = std::make_unique<
        HyperClockCache<uint64_t, std::shared_ptr<Block>>>(std::move(options));

    std::atomic<uint64_t> operations{0};
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    std::vector<std::thread> workers;
    workers.reserve(thread_count);

    for (unsigned thread_index = 0; thread_index < thread_count; ++thread_index) {
        workers.emplace_back([&, thread_index]() {
            std::mt19937_64 rng(0x9e3779b97f4a7c15ULL +
                                 static_cast<uint64_t>(thread_index) *
                                     0xbf58476d1ce4e5b9ULL);

            while (std::chrono::steady_clock::now() < deadline) {
                const uint64_t choice = rng() % 100U;
                const uint64_t key = rng() % static_cast<uint64_t>(key_count);

                if (choice < 55U) {
                    auto handle = cache->Lookup(key);
                    if (handle.has_value()) {
                        HCC_CHECK_EQ(handle->key(), key);
                        const std::shared_ptr<Block>& block = handle->value();
                        HCC_CHECK(block != nullptr);
                        HCC_CHECK_EQ(block->id, key);
                        handle->Release();
                    }
                } else if (choice < 82U) {
                    auto block = std::make_shared<Block>(key, tracker);
                    auto result = cache->Insert(key, std::move(block), block_charge);
                    HCC_CHECK(result.status == InsertStatus::kInserted ||
                              result.status == InsertStatus::kDuplicate);
                    HCC_CHECK(result.handle.Valid());
                    result.handle.Release();
                } else if (choice < 94U) {
                    cache->Erase(key);
                } else {
                    cache->Drain();
                }

                operations.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (std::thread& worker : workers) {
        worker.join();
    }

    cache->Drain();

    const hcc::CacheDebugReport report = cache->DebugVerify();
    if (!report.ok) {
        for (const std::string& error : report.errors) {
            std::fprintf(stderr, "stress probe chain error: %s\n", error.c_str());
        }
    }
    HCC_CHECK(report.ok);

    const std::vector<uint64_t> keys = cache->DebugKeys();
    for (uint64_t key : keys) {
        auto handle = cache->Lookup(key);
        HCC_CHECK(handle.has_value());
        HCC_CHECK_EQ(handle->key(), key);
        HCC_CHECK(handle->value() != nullptr);
        HCC_CHECK_EQ(handle->value()->id, key);
        handle->Release();
    }
    cache->Drain();

    HCC_CHECK_EQ(cache->outstanding_handles(), 0U);
    if (tracker->live.load() != cache->live_entries()) {
        std::fprintf(stderr,
                     "live accounting mismatch: tracker=%zu cache=%zu "
                     "tracker_created=%llu tracker_destroyed=%llu "
                     "retired_callbacks=%llu evictions=%llu\n",
                     tracker->live.load(), cache->live_entries(),
                     static_cast<unsigned long long>(tracker->created.load()),
                     static_cast<unsigned long long>(tracker->destroyed.load()),
                     static_cast<unsigned long long>(
                         tracker->eviction_callbacks.load()),
                     static_cast<unsigned long long>(cache->eviction_count()));
    }
    HCC_CHECK_EQ(tracker->live.load(), cache->live_entries());

    const uint64_t total_operations = operations.load();
    std::fprintf(stdout,
                 "stress ok: threads=%u seconds=%zu keys=%zu operations=%llu "
                 "lookups=%llu hits=%llu evictions=%llu callbacks=%llu "
                 "blocks_live=%zu created=%llu destroyed=%llu\n",
                 thread_count, seconds, key_count,
                 static_cast<unsigned long long>(total_operations),
                 static_cast<unsigned long long>(cache->lookup_calls()),
                 static_cast<unsigned long long>(cache->successful_lookups()),
                 static_cast<unsigned long long>(cache->eviction_count()),
                 static_cast<unsigned long long>(
                     tracker->eviction_callbacks.load()),
                 tracker->live.load(),
                 static_cast<unsigned long long>(tracker->created.load()),
                 static_cast<unsigned long long>(tracker->destroyed.load()));

    cache.reset();
    HCC_CHECK_EQ(tracker->live.load(), 0U);
    HCC_CHECK_EQ(tracker->created.load(), tracker->destroyed.load());
}

} // namespace

int main() {
    TestMetadataLayout();
    TestBasicLookupDuplicateAndRelease();
    TestZombieReleaseInvokesCallbackAndBilling();
    TestConcurrentSameKeyDeduplication();
    TestClockEvictionAndProbeChains();
    TestPinnedEntriesSurviveClock();
    TestStrictCapacityAllPinnedRejects();
    RunConcurrentStress();

    std::puts("All HyperClockCache tests passed");
    return 0;
}
