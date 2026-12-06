#include "bcache/bcache.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace bcache_test {

using namespace bcache;

class TestFailure : public std::runtime_error {
public:
    explicit TestFailure(const std::string& message) : std::runtime_error(message) {}
};

#define BC_CHECK(condition)                                                                       \
    do {                                                                                         \
        if (!(condition)) {                                                                      \
            throw TestFailure(std::string("CHECK failed: ") + #condition + " at " + __FILE__ +    \
                              ":" + std::to_string(__LINE__));                                   \
        }                                                                                        \
    } while (0)

void fill_pattern(std::vector<uint8_t>& buffer, uint32_t seed, uint32_t sequence) {
    for (std::size_t index = 0; index < buffer.size(); ++index) {
        const uint32_t mixed = seed * 2654435761U + sequence * 2246822519U +
                              static_cast<uint32_t>(index) * 3266489917U;
        buffer[index] = static_cast<uint8_t>((mixed >> 13) ^ static_cast<uint32_t>(index & 0x7FU));
    }
}

void test_bplus_tree_order_generation_and_gc() {
    constexpr uint16_t generation = 0;
    IntervalBPlusTree<uint16_t> tree(4, 4);
    BucketTable<uint16_t> table(8);

    for (uint64_t lba = 0; lba < 220; ++lba) {
        const BucketId bucket = static_cast<BucketId>(lba % 8);
        tree.insert(IntervalBPlusTree<uint16_t>::Record{lba, lba + 1, bucket, generation});
        tree.insert(IntervalBPlusTree<uint16_t>::Record{
            lba, lba + 1, bucket, static_cast<uint16_t>(generation + 1)});
    }

    BC_CHECK(tree.size() == 440U);
    BC_CHECK(tree.height() >= 2U);
    BC_CHECK(tree.leaf_count() > 1U);

    const std::vector<IntervalBPlusTree<uint16_t>::Record> ordered = tree.collect();
    for (std::size_t index = 1; index < ordered.size(); ++index) {
        const auto& previous = ordered[index - 1];
        const auto& current = ordered[index];
        const bool ordered_pair =
            previous.start_lba < current.start_lba ||
            (previous.start_lba == current.start_lba &&
             (previous.end_lba < current.end_lba ||
              (previous.end_lba == current.end_lba &&
               (previous.bucket < current.bucket ||
                (previous.bucket == current.bucket &&
                 previous.generation <= current.generation)))));
        BC_CHECK(ordered_pair);
    }

    for (uint64_t lba = 0; lba < 220; ++lba) {
        const auto* record = tree.find_valid_containing(lba, table);
        BC_CHECK(record != nullptr);
        BC_CHECK(record->generation == generation);
        BC_CHECK(record->start_lba == lba);
    }

    const size_t removed = tree.gc(table);
    BC_CHECK(removed == 220U);
    BC_CHECK(tree.size() == 220U);
    BC_CHECK(tree.gc(table) == 0U);

    for (uint64_t lba = 0; lba < 220; ++lba) {
        const auto* record = tree.find_valid_containing(lba, table);
        BC_CHECK(record != nullptr);
        BC_CHECK(record->generation == 0);
    }
}

template <typename Generation>
void test_generation_wrap_prevents_aba() {
    using Record = typename IntervalBPlusTree<Generation>::Record;
    const Generation maximum = std::numeric_limits<Generation>::max();
    BucketTable<Generation> table(2, static_cast<Generation>(4));
    IntervalBPlusTree<Generation> tree(4, 4);

    table[0].allocated = true;
    tree.insert(Record{
        0, 1, 0, static_cast<Generation>(0)});

    table.set_generation_for_test(0, maximum);
    BC_CHECK(table.wrap_gc_due(maximum));
    BC_CHECK(tree.gc(table) == 1U);
    BC_CHECK(tree.empty());

    const Generation wrapped = table.advance_generation(0);
    BC_CHECK(wrapped == static_cast<Generation>(0));
    BC_CHECK(table.generation(0) == static_cast<Generation>(0));

    table[0].allocated = true;
    tree.insert(Record{
        0, 1, 0, static_cast<Generation>(0)});

    const auto* found = tree.find_valid_containing(0, table);
    BC_CHECK(found != nullptr);
    BC_CHECK(found->bucket == 0);
    BC_CHECK(found->generation == static_cast<Generation>(0));
    BC_CHECK(tree.size() == 1U);
}

void test_priority_allocator_decay_and_dirty_protection() {
    PriorityBucketAllocator<uint16_t> allocator(4);

    BC_CHECK(allocator.acquire() == 0U);
    BC_CHECK(allocator.acquire() == 1U);
    BC_CHECK(allocator.acquire() == 2U);
    BC_CHECK(allocator.acquire() == 3U);
    BC_CHECK(allocator.free_count() == 0U);
    BC_CHECK(allocator.clean_count() == 4U);
    BC_CHECK(allocator.lowest_priority_clean_bucket() == 0U);

    allocator.decay_priorities(100);
    BC_CHECK(allocator.table()[0].priority ==
             static_cast<uint16_t>(std::numeric_limits<uint16_t>::max() - 100));

    allocator.mark_dirty(0, 4096);
    BC_CHECK(allocator.clean_count() == 3U);
    BC_CHECK(allocator.lowest_priority_clean_bucket() == 1U);

    allocator.touch(1);
    BC_CHECK(allocator.lowest_priority_clean_bucket() == 2U);

    const BucketId victim = allocator.acquire();
    BC_CHECK(victim == 2U);
    BC_CHECK(allocator.free_count() == 0U);
    BC_CHECK(allocator.table().generation(2) == 1U);
    BC_CHECK(allocator.table()[2].allocated);
    BC_CHECK(allocator.clean_count() == 3U);

    allocator.mark_dirty(1, 4096);
    allocator.mark_dirty(2, 4096);
    allocator.mark_dirty(3, 4096);
    BC_CHECK(allocator.clean_count() == 0U);
    BC_CHECK(allocator.acquire() == kInvalidBucket);

    allocator.mark_clean(0);
    BC_CHECK(allocator.clean_count() == 1U);
    const BucketId evicted_clean = allocator.acquire();
    BC_CHECK(evicted_clean == 0U);
    BC_CHECK(allocator.table().generation(0) == 1U);
}

void test_dirty_scanner_merges_orders_and_batches() {
    DirtyKeyScanner scanner(4096);

    scanner.mark_dirty(0, 1);
    scanner.mark_dirty(2, 1);
    scanner.mark_dirty(1, 1);
    BC_CHECK(scanner.interval_count() == 1U);
    std::vector<LbaRange> merged = scanner.merged_ranges();
    BC_CHECK(merged.size() == 1U);
    BC_CHECK(merged[0].start == 0);
    BC_CHECK(merged[0].count == 3);

    scanner.mark_dirty(10, 2);
    scanner.mark_dirty(12, 1);
    BC_CHECK(scanner.interval_count() == 2U);

    std::vector<LbaRange> batch = scanner.take_batch(2ULL * 4096ULL);
    BC_CHECK(batch.size() == 1U);
    BC_CHECK(batch[0].start == 0);
    BC_CHECK(batch[0].count == 2);

    scanner.clear_range(0, 2);
    merged = scanner.merged_ranges();
    BC_CHECK(merged.size() == 2U);
    BC_CHECK(merged[0].start == 2);
    BC_CHECK(merged[0].count == 1);
    BC_CHECK(merged[1].start == 10);
    BC_CHECK(merged[1].count == 3);

    batch = scanner.take_batch(std::numeric_limits<uint64_t>::max());
    BC_CHECK(batch.size() == 2U);
    BC_CHECK(batch[0].start == 2);
    BC_CHECK(batch[1].start == 10);

    scanner.clear_range(2, 1);
    scanner.clear_range(10, 3);
    BC_CHECK(scanner.dirty_bytes() == 0U);
}

void test_pi_burst_convergence_and_anti_windup() {
    PiWritebackConfig config;
    config.capacity_bytes = 64ULL * 1024ULL * 1024ULL;
    config.target_percent = 10.0;
    config.proportional_gain_per_second = 0.05;
    config.integral_gain_per_second_squared = 0.005;
    config.min_rate_bytes_per_second = 0.0;
    config.max_rate_bytes_per_second = 8.0 * 1024.0 * 1024.0;
    config.sample_period_seconds = 0.1;

    WritebackPiController controller(config);
    const uint64_t target_bytes = static_cast<uint64_t>(controller.target_bytes());
    uint64_t dirty_bytes = 40ULL * 1024ULL * 1024ULL;

    std::vector<double> rates;
    rates.reserve(240);
    double largest_cycle_jump = 0.0;
    int direction_reversals = 0;
    double previous_delta = 0.0;
    int converged_cycle = -1;
    uint64_t converged_dirty_bytes = 0;

    for (int cycle = 0; cycle < 240; ++cycle) {
        const double rate = controller.update(dirty_bytes, config.sample_period_seconds);
        const uint64_t budget = controller.cycle_budget_bytes();
        const uint64_t flushed = std::min(dirty_bytes, budget);
        dirty_bytes -= flushed;
        rates.push_back(rate);

        if (converged_cycle < 0 &&
            std::abs(static_cast<double>(dirty_bytes) - controller.target_bytes()) <=
                1.5 * 1024.0 * 1024.0) {
            converged_cycle = cycle;
            converged_dirty_bytes = dirty_bytes;
        }

        if (cycle > 0) {
            largest_cycle_jump = std::max(largest_cycle_jump, std::abs(rate - rates[cycle - 1]));
            const double delta = rate - rates[cycle - 1];
            if (std::abs(delta) > 1.0) {
                if (previous_delta != 0.0 && std::signbit(delta) != std::signbit(previous_delta)) {
                    ++direction_reversals;
                }
                previous_delta = delta;
            }
        }

        BC_CHECK(rate >= config.min_rate_bytes_per_second);
        BC_CHECK(rate <= config.max_rate_bytes_per_second + 1.0);
    }

    const double final_percent =
        100.0 * static_cast<double>(dirty_bytes) / config.capacity_bytes;
    std::cout << "[INFO] PI burst final dirty=" << dirty_bytes / (1024ULL * 1024ULL)
              << " MiB (" << final_percent << "%), target="
              << target_bytes / (1024ULL * 1024ULL) << " MiB, max jump="
              << largest_cycle_jump / (1024.0 * 1024.0) << " MiB/s, reversals="
              << direction_reversals << '\n';

    BC_CHECK(dirty_bytes <= target_bytes + 2ULL * 1024ULL * 1024ULL);
    const uint64_t capacity_bytes = static_cast<uint64_t>(config.capacity_bytes);
    BC_CHECK(dirty_bytes <= capacity_bytes / 2ULL);
    BC_CHECK(converged_cycle >= 0);
    BC_CHECK(converged_cycle < 240);
    BC_CHECK(std::abs(static_cast<double>(converged_dirty_bytes) - controller.target_bytes()) <=
             1.5 * 1024.0 * 1024.0);
    BC_CHECK(rates.front() <= 0.30 * config.max_rate_bytes_per_second);
    BC_CHECK(largest_cycle_jump <= 0.18 * config.max_rate_bytes_per_second);
    BC_CHECK(direction_reversals <= 3);

    PiWritebackConfig windup_config = config;
    windup_config.proportional_gain_per_second = 1.0;
    windup_config.integral_gain_per_second_squared = 1.0;
    windup_config.max_rate_bytes_per_second = 1.0 * 1024.0 * 1024.0;
    windup_config.capacity_bytes = 100.0 * 1024.0 * 1024.0;
    windup_config.target_percent = 10.0;
    WritebackPiController windup_controller(windup_config);

    for (int cycle = 0; cycle < 80; ++cycle) {
        const double rate = windup_controller.update(100ULL * 1024ULL * 1024ULL, 0.1);
        BC_CHECK(rate <= windup_config.max_rate_bytes_per_second + 1.0);
        BC_CHECK(std::isfinite(windup_controller.integral_term()));
    }

    const double recovered_rate =
        windup_controller.update(static_cast<uint64_t>(windup_controller.target_bytes()), 0.1);
    BC_CHECK(recovered_rate <= 1.0);
}

void test_engine_pi_writeback_loop_flushes_ordered_data() {
    constexpr uint64_t block_size = 4096;
    constexpr uint32_t block_count = 384;

    EngineConfig config;
    config.bucket_count = 32;
    config.bucket_size_bytes = 64U * 1024U;
    config.lba_size_bytes = block_size;
    config.writeback_percent = 10.0;

    auto backing = std::make_unique<MemoryBackingDevice>(4ULL * 1024ULL * 1024ULL);
    MemoryBackingDevice* memory = backing.get();
    WritebackCacheEngine engine(config, std::move(backing));

    std::vector<uint8_t> payload(static_cast<std::size_t>(block_size));
    fill_pattern(payload, 0x1234U, 7U);
    for (uint32_t lba = 0; lba < block_count; ++lba) {
        engine.write_block(static_cast<Lba>(lba), payload);
    }
    BC_CHECK(engine.dirty_bytes() == static_cast<uint64_t>(block_count) * block_size);

    const double target_bytes = engine.writeback_controller().target_bytes();
    for (int cycle = 0; cycle < 160; ++cycle) {
        const FlushResult result = engine.run_pi_writeback_cycle(0.2);
        BC_CHECK(result.written_bytes <= engine.writeback_controller().cycle_budget_bytes());
    }

    const uint64_t dirty_bytes = engine.dirty_bytes();
    std::cout << "[INFO] engine PI final dirty=" << dirty_bytes / 1024ULL
              << " KiB, target=" << static_cast<uint64_t>(target_bytes) / 1024ULL << " KiB\n";
    BC_CHECK(dirty_bytes <= static_cast<uint64_t>(target_bytes) + 256ULL * 1024ULL);

    engine.flush_all();
    for (uint32_t lba = 0; lba < block_count; ++lba) {
        std::vector<uint8_t> actual(static_cast<std::size_t>(block_size));
        memory->read_bytes(static_cast<uint64_t>(lba) * block_size, actual.data(), actual.size());
        BC_CHECK(actual == payload);
        BC_CHECK(engine.read_block(static_cast<Lba>(lba)) == payload);
    }
}

void test_engine_generation_wrap_triggers_gc_and_no_aba() {
    constexpr uint64_t block_size = 4096;
    EngineConfig config;
    config.bucket_count = 2;
    config.bucket_size_bytes = static_cast<uint32_t>(block_size);
    config.lba_size_bytes = block_size;

    auto backing = std::make_unique<MemoryBackingDevice>(8U * block_size);
    MemoryBackingDevice* memory = backing.get();
    WritebackCacheEngine engine(config, std::move(backing));

    std::vector<uint8_t> old_payload(block_size, 0xAA);
    std::vector<uint8_t> other_payload(block_size, 0xBB);
    engine.write_block(0, old_payload);
    engine.write_block(1, other_payload);
    BC_CHECK(engine.flush_all().blocks == 2U);

    engine.debug_force_generation(0, std::numeric_limits<uint16_t>::max());
    std::vector<uint8_t> wrap_payload(block_size, 0xCC);
    engine.write_block(2, wrap_payload);

    BC_CHECK(engine.debug_generation(0) == 0);
    const std::vector<WritebackCacheEngine::IndexRecord> records = engine.debug_records();
    BC_CHECK(records.size() == 2U);
    for (const auto& record : records) {
        BC_CHECK(engine.debug_generation(record.bucket) == record.generation);
    }
    BC_CHECK(!engine.debug_find_lba(0).has_value());
    const auto wrapped_location = engine.debug_find_lba(2);
    BC_CHECK(wrapped_location.has_value());
    BC_CHECK(wrapped_location->bucket == 0);
    BC_CHECK(wrapped_location->generation == 0);
    BC_CHECK(engine.read_block(2) == wrap_payload);

    const std::vector<uint8_t> old_from_backing = engine.read_block(0);
    BC_CHECK(old_from_backing == old_payload);
    BC_CHECK(memory->bytes()[0] == 0xAA);

    std::vector<uint8_t> renewed_payload(block_size, 0x77);
    engine.write_block(0, renewed_payload);
    BC_CHECK(engine.read_block(0) == renewed_payload);
    engine.flush_all();
    std::vector<uint8_t> renewed_from_backing(block_size);
    memory->read_bytes(0, renewed_from_backing.data(), renewed_from_backing.size());
    BC_CHECK(renewed_from_backing == renewed_payload);
}

void test_concurrent_flush_and_owner_overwrites_byte_exact() {
    constexpr uint64_t block_size = 4096;
    constexpr uint32_t writer_count = 4;
    constexpr uint32_t blocks_per_writer = 24;
    constexpr uint32_t total_blocks = writer_count * blocks_per_writer;
    constexpr uint32_t iterations = 48;

    EngineConfig config;
    config.bucket_count = 24;
    config.bucket_size_bytes = 64U * 1024U;
    config.lba_size_bytes = block_size;

    auto backing = std::make_unique<MemoryBackingDevice>(static_cast<uint64_t>(total_blocks) * block_size);
    MemoryBackingDevice* memory = backing.get();
    WritebackCacheEngine engine(config, std::move(backing));

    std::vector<std::vector<uint8_t>> expected(
        total_blocks, std::vector<uint8_t>(static_cast<std::size_t>(block_size), 0));
    std::atomic<bool> stop{false};

    std::vector<std::thread> flushers;
    for (uint32_t flusher = 0; flusher < 2; ++flusher) {
        flushers.emplace_back([&engine, &stop]() {
            while (!stop.load(std::memory_order_relaxed)) {
                engine.flush_cycle(64U * 1024U);
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            engine.flush_cycle(64U * 1024U);
        });
    }

    std::vector<std::thread> writers;
    for (uint32_t writer = 0; writer < writer_count; ++writer) {
        writers.emplace_back([&, writer]() {
            std::vector<uint8_t> payload(static_cast<std::size_t>(block_size));
            const Lba base_lba = static_cast<Lba>(writer) * blocks_per_writer;
            for (uint32_t iteration = 0; iteration < iterations; ++iteration) {
                for (uint32_t block = 0; block < blocks_per_writer; ++block) {
                    const Lba lba = base_lba + block;
                    fill_pattern(payload, writer * 1000U + block, iteration);
                    expected[static_cast<std::size_t>(lba)] = payload;
                    engine.write_block(lba, payload);
                }
            }
        });
    }

    for (std::thread& writer : writers) {
        writer.join();
    }
    stop.store(true, std::memory_order_release);
    for (std::thread& flusher : flushers) {
        flusher.join();
    }

    engine.flush_all();
    for (uint32_t lba = 0; lba < total_blocks; ++lba) {
        std::vector<uint8_t> backing_block(static_cast<std::size_t>(block_size));
        memory->read_bytes(static_cast<uint64_t>(lba) * block_size,
                           backing_block.data(),
                           backing_block.size());
        BC_CHECK(backing_block == expected[lba]);

        const std::vector<uint8_t> cached_block = engine.read_block(static_cast<Lba>(lba));
        BC_CHECK(cached_block == expected[lba]);
    }
}

void test_concurrent_same_block_overwrite_has_no_torn_bytes() {
    constexpr uint64_t block_size = 4096;
    EngineConfig config;
    config.bucket_count = 2;
    config.bucket_size_bytes = static_cast<uint32_t>(block_size);
    config.lba_size_bytes = block_size;

    auto backing = std::make_unique<MemoryBackingDevice>(4U * block_size);
    MemoryBackingDevice* memory = backing.get();
    WritebackCacheEngine engine(config, std::move(backing));

    std::atomic<bool> stop{false};
    std::vector<std::thread> flushers;
    for (int flusher = 0; flusher < 2; ++flusher) {
        flushers.emplace_back([&engine, &stop]() {
            while (!stop.load(std::memory_order_relaxed)) {
                engine.flush_cycle(static_cast<uint64_t>(block_size));
                std::this_thread::yield();
            }
        });
    }

    std::vector<std::thread> writers;
    for (uint32_t writer = 1; writer <= 4; ++writer) {
        writers.emplace_back([&engine, writer]() {
            const std::vector<uint8_t> payload(
                static_cast<std::size_t>(block_size), static_cast<uint8_t>(writer));
            for (uint32_t iteration = 0; iteration < 250; ++iteration) {
                engine.write_block(0, payload);
                if ((iteration & 7U) == 0) {
                    std::this_thread::yield();
                }
            }
        });
    }

    for (std::thread& writer : writers) {
        writer.join();
    }
    stop.store(true, std::memory_order_release);
    for (std::thread& flusher : flushers) {
        flusher.join();
    }
    engine.flush_all();

    const std::vector<uint8_t>& backing_bytes = memory->bytes();
    const uint8_t value = backing_bytes[0];
    BC_CHECK(value >= 1U && value <= 4U);
    for (uint64_t offset = 0; offset < block_size; ++offset) {
        BC_CHECK(backing_bytes[static_cast<std::size_t>(offset)] == value);
    }

    const std::vector<uint8_t> cached = engine.read_block(0);
    BC_CHECK(cached[0] == value);
    for (uint8_t byte : cached) {
        BC_CHECK(byte == value);
    }
}

} // namespace bcache_test

int main() {
    struct TestCase {
        const char* name;
        void (*function)();
    };

    const std::vector<TestCase> tests = {
        {"bplus-tree-order-generation-gc", bcache_test::test_bplus_tree_order_generation_and_gc},
        {"generation-wrap-uint8-aba", []() { bcache_test::test_generation_wrap_prevents_aba<uint8_t>(); }},
        {"generation-wrap-uint16-aba", []() { bcache_test::test_generation_wrap_prevents_aba<uint16_t>(); }},
        {"priority-allocator-dirty-protection", bcache_test::test_priority_allocator_decay_and_dirty_protection},
        {"dirty-keybuf-scanner", bcache_test::test_dirty_scanner_merges_orders_and_batches},
        {"pi-burst-convergence-anti-windup", bcache_test::test_pi_burst_convergence_and_anti_windup},
        {"engine-pi-writeback-loop", bcache_test::test_engine_pi_writeback_loop_flushes_ordered_data},
        {"engine-generation-wrap-gc-aba", bcache_test::test_engine_generation_wrap_triggers_gc_and_no_aba},
        {"concurrent-flush-owner-overwrites", bcache_test::test_concurrent_flush_and_owner_overwrites_byte_exact},
        {"concurrent-same-block-no-torn-bytes", bcache_test::test_concurrent_same_block_overwrite_has_no_torn_bytes},
    };

    int failures = 0;
    for (const TestCase& test : tests) {
        try {
            test.function();
            std::cout << "[PASS] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cerr << "[FAIL] " << test.name << ": " << error.what() << '\n';
        }
    }

    if (failures != 0) {
        std::cerr << failures << " test group(s) failed\n";
        return 1;
    }
    std::cout << "All bcache C++17 tests passed (" << tests.size() << " groups)\n";
    return 0;
}
