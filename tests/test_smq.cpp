#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <iostream>
#include <map>
#include <thread>
#include <vector>

#include "smq/engine.hpp"
#include "trace_util.hpp"

using namespace smq;
using namespace smq_test;

namespace {

int g_failures = 0;

#define CHECK(condition)                                                                          \
    do {                                                                                           \
        if (!(condition)) {                                                                       \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__ << " CHECK(" #condition ")\n";   \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

#define CHECK_EQ(actual, expected)                                                                \
    do {                                                                                           \
        auto check_actual = (actual);                                                              \
        auto check_expected = (expected);                                                         \
        if (!(check_actual == check_expected)) {                                                  \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__ << " CHECK_EQ(" #actual ", "     \
                      << #expected << ")\n";                                                       \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kPayloadMagic = 0x534d000000000000ULL;

std::vector<uint8_t> make_payload(uint32_t writer, uint64_t sequence, uint32_t block_size) {
    std::vector<uint8_t> data(block_size, 0);
    const uint64_t tag = kPayloadMagic |
                         (static_cast<uint64_t>(writer & 0xffU) << 24) |
                         (sequence & 0x00ffffffULL);
    for (uint32_t offset = 0; offset + 8U <= block_size; offset += 8U) {
        std::memcpy(data.data() + offset, &tag, sizeof(tag));
    }
    return data;
}

bool decode_payload(const std::vector<uint8_t> &data, uint32_t &writer, uint64_t &sequence) {
    if (data.size() != 64U) {
        return false;
    }
    uint64_t first = 0;
    std::memcpy(&first, data.data(), sizeof(first));
    if ((first & 0xffff000000000000ULL) != 0x534d000000000000ULL) {
        return false;
    }
    for (std::size_t offset = 0; offset < data.size(); offset += 8U) {
        uint64_t word = 0;
        std::memcpy(&word, data.data() + offset, sizeof(word));
        if (word != first) {
            return false;
        }
    }
    writer = static_cast<uint32_t>((first >> 24) & 0xffULL);
    sequence = first & 0x00ffffffULL;
    return true;
}

EngineConfig make_engine_config(uint32_t cache_blocks, uint32_t block_size,
                                uint64_t device_blocks, CacheMode cache_mode) {
    EngineConfig config;
    config.device_blocks = device_blocks;
    config.block_size = block_size;
    config.policy.cache_blocks = cache_blocks;
    config.policy.hotspot_slots = cache_blocks * 2U;
    config.policy.region_blocks = 4;
    config.policy.aging_period_accesses = 256;
    config.policy.decay_percent = 60;
    config.policy.score_quantum = 64;
    config.policy.access_score = 128;
    config.policy.promotion_level = 0;
    config.policy.promotion_min_region_hits = 1;
    config.policy.promotion_budget_per_epoch = 4096;
    config.policy.scan_threshold = 16;
    config.policy.scan_cooldown_accesses = 32;
    config.policy.jitter_range = 16;
    config.policy.writeback_batch = 8;
    config.policy.dirty_high_watermark = 0.60;
    config.policy.dirty_low_watermark = 0.30;
    config.policy.cache_mode = cache_mode;
    config.policy.rng_seed = 0x534d515445535431ULL;
    return config;
}

void test_metadata_codec() {
    MetadataImage image;
    image.block_size = 64;
    image.cache_blocks = 4;
    image.device_blocks = 16;
    image.sequence = 42;
    image.entries.push_back(MetadataEntry{0, 10, kMetadataValid | kMetadataDirty, 7, 0});
    image.entries.push_back(MetadataEntry{3, 11, kMetadataValid, 63, 0});

    const std::vector<uint8_t> bytes = image.encode();
    const MetadataImage decoded = MetadataImage::decode(bytes);
    CHECK_EQ(decoded.entries.size(), 2U);
    CHECK_EQ(decoded.entries[0].slot, 0U);
    CHECK_EQ(decoded.entries[0].block, 10ULL);
    CHECK_EQ(decoded.entries[0].priority_level, 7U);
    CHECK((decoded.entries[0].flags & kMetadataDirty) != 0);
    CHECK_EQ(decoded.entries[1].slot, 3U);
    CHECK_EQ(decoded.entries[1].priority_level, 63U);

    std::vector<uint8_t> corrupted = bytes;
    corrupted[10] = static_cast<uint8_t>(corrupted[10] ^ 0xffU);
    bool rejected = false;
    try {
        MetadataImage::decode(corrupted);
    } catch (const MetadataError &) {
        rejected = true;
    }
    CHECK(rejected);
}

void test_queue_mechanics() {
    DeterministicRng rng(12345);
    for (uint64_t i = 0; i < 1000; ++i) {
        CHECK(rng.below(64) < 64U);
        const int64_t bias = rng.symmetric_bias(8);
        CHECK(bias >= -8 && bias <= 8);
    }

    SmqConfig hot_config;
    hot_config.cache_blocks = 4;
    hot_config.hotspot_slots = 8;
    hot_config.region_blocks = 1;
    hot_config.aging_period_accesses = 0;
    hot_config.decay_percent = 50;
    hot_config.score_quantum = 1;
    hot_config.access_score = 1000;
    hot_config.promotion_level = 0;
    hot_config.promotion_min_region_hits = 1;
    hot_config.jitter_range = 0;
    SmqPolicy hot_policy(hot_config);
    CHECK(!hot_policy.simulate_read(0));
    CHECK(hot_policy.is_cached(0));
    CHECK_EQ(hot_policy.priority_level(0), static_cast<uint8_t>(63));
    CHECK_EQ(hot_policy.clean_queues()[63].size(), 1U);

    SmqConfig aging_config = hot_config;
    aging_config.cache_blocks = 16;
    aging_config.hotspot_slots = 8;
    aging_config.access_score = 1;
    SmqPolicy aging_policy(aging_config);
    for (BlockId block = 0; block < 16; ++block) {
        CHECK(!aging_policy.simulate_read(block));
    }
    CHECK_EQ(aging_policy.clean_queues()[1].size(), 16U);
    aging_policy.age();
    CHECK_EQ(aging_policy.clean_queues()[0].size(), 16U);
    CHECK_EQ(aging_policy.priority_level(0), static_cast<uint8_t>(0));

    SequentialScanner scanner(4);
    CHECK(!scanner.observe(0));
    CHECK(!scanner.observe(1));
    CHECK(!scanner.observe(2));
    CHECK(scanner.observe(3));
    CHECK(!scanner.observe(100));
}

void test_scan_bypass() {
    SmqConfig config;
    config.cache_blocks = 16;
    config.hotspot_slots = 32;
    config.region_blocks = 1;
    config.aging_period_accesses = 0;
    config.score_quantum = 128;
    config.access_score = 256;
    config.promotion_level = 0;
    config.promotion_min_region_hits = 1;
    config.scan_threshold = 4;
    config.scan_cooldown_accesses = 10000;
    config.jitter_range = 0;
    SmqPolicy policy(config);

    for (BlockId block = 0; block < 32; ++block) {
        policy.simulate_read(block);
    }
    CHECK_EQ(policy.stats().scan_bypasses, 29ULL);
    CHECK_EQ(policy.cache_size(), 3U);
    CHECK(policy.is_cached(0));
    CHECK(policy.is_cached(1));
    CHECK(policy.is_cached(2));
    CHECK(!policy.is_cached(3));
}

void test_hit_ratio_comparison() {
    const ComparisonMetrics metrics = run_contention_comparison();
    const double smq_zipf_ratio =
        100.0 * static_cast<double>(metrics.smq_zipf_hits) / static_cast<double>(metrics.zipf_accesses);
    const double lru_zipf_ratio =
        100.0 * static_cast<double>(metrics.lru_zipf_hits) / static_cast<double>(metrics.zipf_accesses);
    const uint64_t smq_total = metrics.smq_zipf_hits + metrics.smq_scan_hits;
    const uint64_t lru_total = metrics.lru_zipf_hits + metrics.lru_scan_hits;

    std::cout << "  Zipf hit ratios: SMQ=" << smq_zipf_ratio << "% LRU=" << lru_zipf_ratio << "%\n";
    CHECK(metrics.smq_zipf_hits > metrics.lru_zipf_hits);
    CHECK(smq_zipf_ratio > lru_zipf_ratio + 15.0);
    CHECK(smq_total > lru_total * 140U / 100U);
    CHECK(metrics.smq_stats.scan_bypasses > 50000ULL);
}

void test_writeback_and_writethrough() {
    {
        SmqEngine engine(make_engine_config(8, 64, 64, CacheMode::WriteBack));
        const std::vector<uint8_t> payload = make_payload(1, 42, 64);
        engine.write_block(0, payload);
        CHECK(engine.is_cached(0));
        CHECK(engine.block_state(0) == BlockState::Dirty);
        CHECK_EQ(engine.stats().dirty_entries, 1U);
        CHECK(engine.flush_block(0));
        CHECK(engine.block_state(0) == BlockState::Clean);
        CHECK_EQ(engine.stats().dirty_entries, 0U);
        CHECK(engine.read_host_block(0) == payload);
        CHECK(engine.read_block(0) == payload);
    }
    {
        SmqEngine engine(make_engine_config(8, 64, 64, CacheMode::WriteThrough));
        const std::vector<uint8_t> payload = make_payload(2, 77, 64);
        engine.write_block(1, payload);
        CHECK(engine.is_cached(1));
        CHECK(engine.block_state(1) == BlockState::Clean);
        CHECK_EQ(engine.stats().dirty_entries, 0U);
        CHECK(engine.read_host_block(1) == payload);
        CHECK(engine.read_block(1) == payload);
    }
}

void test_replacement_writeback_order() {
    SmqEngine engine(make_engine_config(4, 32, 64, CacheMode::WriteBack));
    std::map<BlockId, std::vector<uint8_t>> expected;
    for (uint32_t id = 0; id < 4; ++id) {
        const std::vector<uint8_t> payload = make_payload(id + 1U, 100U + id, 32);
        engine.write_block(static_cast<BlockId>(id), payload);
        expected.emplace(id, payload);
    }
    CHECK_EQ(engine.stats().dirty_entries, 4U);

    const std::vector<uint8_t> host_block4_before = engine.read_host_block(4);
    const std::vector<uint8_t> read_block4 = engine.read_block(4);
    CHECK(read_block4 == host_block4_before);
    CHECK_EQ(engine.stats().cache_entries, 4U);

    std::size_t cached_dirty = 0;
    std::size_t evicted_dirty = 0;
    for (uint32_t id = 0; id < 4; ++id) {
        const BlockId block = static_cast<BlockId>(id);
        if (engine.is_cached(block)) {
            if (engine.block_state(block) == BlockState::Dirty) {
                ++cached_dirty;
            }
        } else {
            ++evicted_dirty;
            CHECK(engine.read_host_block(block) == expected.at(block));
        }
    }
    CHECK_EQ(evicted_dirty, 1U);
    CHECK_EQ(cached_dirty, 3U);

    CHECK_EQ(engine.flush_all_dirty(), 3U);
    CHECK_EQ(engine.stats().dirty_entries, 0U);
    for (const auto &[block, payload] : expected) {
        CHECK(engine.read_host_block(block) == payload);
        CHECK(engine.read_block(block) == payload);
    }
}

void test_dirty_high_watermark() {
    EngineConfig config = make_engine_config(8, 64, 64, CacheMode::WriteBack);
    config.policy.dirty_high_watermark = 0.75;
    config.policy.dirty_low_watermark = 0.50;
    config.policy.writeback_batch = 4;
    SmqEngine engine(config);

    for (uint32_t id = 0; id < 8; ++id) {
        engine.write_block(id, make_payload(id + 1U, 900U + id, 64));
    }
    CHECK(engine.dirty_ratio() >= 0.99);
    const std::size_t written = engine.flush_to_low_watermark();
    CHECK(written >= 4U);
    CHECK(engine.stats().dirty_entries <= 4U);
    engine.flush_all_dirty();
    CHECK_EQ(engine.stats().dirty_entries, 0U);
    for (uint32_t id = 0; id < 8; ++id) {
        const std::vector<uint8_t> expected = make_payload(id + 1U, 900U + id, 64);
        CHECK(engine.read_host_block(id) == expected);
    }
}

void test_concurrent_consistency() {
    {
        SmqEngine engine(make_engine_config(8, 64, 128, CacheMode::WriteBack));
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> write_count{0};
        std::atomic<uint64_t> corruption_count{0};
        std::vector<std::thread> workers;
        for (BlockId block = 0; block < 8; ++block) {
            engine.write_block(block, make_payload(0, 0, 64));
        }

        for (uint32_t writer = 0; writer < 4; ++writer) {
            workers.emplace_back([&, writer]() {
                uint64_t sequence = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    for (uint32_t slot = 0; slot < 2; ++slot) {
                        const BlockId block = static_cast<BlockId>(writer * 2U + slot);
                        engine.write_block(block, make_payload(writer, ++sequence, 64));
                        write_count.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (uint32_t reader = 0; reader < 4; ++reader) {
            workers.emplace_back([&]() {
                while (!stop.load(std::memory_order_relaxed)) {
                    for (BlockId block = 0; block < 8; ++block) {
                        const std::vector<uint8_t> data = engine.read_block(block);
                        uint32_t writer = 0;
                        uint64_t sequence = 0;
                        if (!decode_payload(data, writer, sequence)) {
                            corruption_count.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            });
        }
        workers.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                engine.flush_to_low_watermark();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        stop.store(true, std::memory_order_relaxed);
        for (std::thread &worker : workers) {
            worker.join();
        }

        engine.flush_all_dirty();
        CHECK(write_count.load() > 1000U);
        CHECK_EQ(corruption_count.load(), 0ULL);
        CHECK_EQ(engine.stats().dirty_entries, 0U);
        for (BlockId block = 0; block < 8; ++block) {
            const std::vector<uint8_t> cached = engine.read_block(block);
            const std::vector<uint8_t> host = engine.read_host_block(block);
            CHECK(cached == host);
            uint32_t writer = 0;
            uint64_t sequence = 0;
            CHECK(decode_payload(cached, writer, sequence));
        }
    }

    {
        SmqEngine engine(make_engine_config(16, 64, 64, CacheMode::WriteBack));
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> write_count{0};
        std::atomic<uint64_t> corruption_count{0};
        std::vector<std::thread> workers;
        engine.write_block(0, make_payload(0, 0, 64));

        for (uint32_t writer = 0; writer < 8; ++writer) {
            workers.emplace_back([&, writer]() {
                uint64_t sequence = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    engine.write_block(0, make_payload(writer, ++sequence, 64));
                    write_count.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (uint32_t reader = 0; reader < 4; ++reader) {
            workers.emplace_back([&]() {
                while (!stop.load(std::memory_order_relaxed)) {
                    const std::vector<uint8_t> data = engine.read_block(0);
                    uint32_t writer = 0;
                    uint64_t sequence = 0;
                    if (!decode_payload(data, writer, sequence)) {
                        corruption_count.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        workers.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                engine.flush_block(0);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });

        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        stop.store(true, std::memory_order_relaxed);
        for (std::thread &worker : workers) {
            worker.join();
        }

        engine.flush_all_dirty();
        CHECK(write_count.load() > 1000U);
        CHECK_EQ(corruption_count.load(), 0ULL);
        const std::vector<uint8_t> cached = engine.read_block(0);
        CHECK(cached == engine.read_host_block(0));
        uint32_t writer = 0;
        uint64_t sequence = 0;
        CHECK(decode_payload(cached, writer, sequence));
    }
}

struct CrashInjection : std::runtime_error {
    CrashInjection() : std::runtime_error("simulated unexpected power loss") {}
};

void test_crash_recovery() {
    EngineConfig config = make_engine_config(8, 64, 64, CacheMode::WriteBack);
    SmqEngine engine(config);
    std::map<BlockId, std::vector<uint8_t>> expected;

    for (uint32_t i = 0; i < 4; ++i) {
        const BlockId block = 10U + static_cast<BlockId>(i);
        const std::vector<uint8_t> payload = make_payload(i + 1U, 500U + i, 64);
        engine.write_block(block, payload);
        expected.emplace(block, payload);
    }

    EngineSnapshot crash_snapshot;
    bool crash_injected = false;
    engine.set_io_hook([&](IoPhase phase, BlockId block, SmqEngine &active) {
        if (phase == IoPhase::AfterWriteback && block == 11 && !crash_injected) {
            crash_injected = true;
            crash_snapshot = active.snapshot();
            throw CrashInjection();
        }
    });

    bool crash_caught = false;
    try {
        engine.flush_all_dirty();
    } catch (const CrashInjection &) {
        crash_caught = true;
    }
    CHECK(crash_caught);
    CHECK(crash_injected);

    MetadataImage crashed_metadata;
    bool metadata_decoded = false;
    try {
        crashed_metadata = MetadataImage::decode(crash_snapshot.metadata);
        metadata_decoded = true;
    } catch (const MetadataError &) {
        metadata_decoded = false;
    }
    CHECK(metadata_decoded);
    bool crashed_bitmap_has_dirty = false;
    for (const MetadataEntry &entry : crashed_metadata.entries) {
        if ((entry.flags & kMetadataDirty) != 0) {
            crashed_bitmap_has_dirty = true;
        }
    }
    CHECK(crashed_bitmap_has_dirty);

    std::unique_ptr<SmqEngine> recovered;
    bool recovery_built = false;
    try {
        recovered = SmqEngine::recover(config, crash_snapshot);
        recovered->recover_after_crash();
        recovery_built = true;
    } catch (const std::exception &error) {
        std::cerr << "Recovery failed: " << error.what() << '\n';
    }
    CHECK(recovery_built);

    if (recovery_built) {
        for (const auto &[block, payload] : expected) {
            CHECK(recovered->read_block(block) == payload);
            CHECK(recovered->read_host_block(block) == payload);
        }
        const MetadataImage recovered_metadata = recovered->metadata_image();
        for (const MetadataEntry &entry : recovered_metadata.entries) {
            CHECK((entry.flags & kMetadataDirty) == 0);
        }
        CHECK_EQ(recovered->dirty_metadata_count(), 0ULL);
    }
}

void run_section(const char *name, void (*test)()) {
    std::cout << "[ RUN  ] " << name << '\n';
    try {
        test();
    } catch (const std::exception &error) {
        std::cerr << "[EXCEPTION] " << name << ": " << error.what() << '\n';
        ++g_failures;
    }
    std::cout << "[ DONE ] " << name << " (total failures=" << g_failures << ")\n";
}

} // namespace

int main() {
    run_section("metadata_crc", test_metadata_codec);
    run_section("queue_aging_jitter", test_queue_mechanics);
    run_section("sequential_scan_bypass", test_scan_bypass);
    run_section("smq_vs_lru_hit_ratio", test_hit_ratio_comparison);
    run_section("writeback_writethrough_state", test_writeback_and_writethrough);
    run_section("replacement_writeback_order", test_replacement_writeback_order);
    run_section("dirty_high_watermark", test_dirty_high_watermark);
    run_section("concurrent_consistency", test_concurrent_consistency);
    run_section("crash_metadata_recovery", test_crash_recovery);

    if (g_failures == 0) {
        std::cout << "ALL SMQ TESTS PASSED\n";
        return 0;
    }
    std::cerr << g_failures << " CHECK(S) FAILED\n";
    return 1;
}
