#include "gsb/generational_slab_cache.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using gsb::slab::CacheConfig;
using gsb::slab::CacheStats;
using gsb::slab::ClassStats;
using gsb::slab::Generation;
using gsb::slab::ItemRef;
using gsb::slab::PutStatus;
using gsb::slab::RebalanceReport;
using gsb::slab::SlabCache;

namespace {

int g_failure_count = 0;

#define GSB_CHECK(condition)                                                                   \
    do {                                                                                      \
        if (!(condition)) {                                                                   \
            std::cerr << "CHECK failed: " #condition << " at " << __FILE__ << ":" << __LINE__  \
                      << '\n';                                                                 \
            return false;                                                                      \
        }                                                                                      \
    } while (0)

#define GSB_CHECK_EQ(actual, expected)                                                         \
    do {                                                                                      \
        auto gsb_actual_value = (actual);                                                     \
        auto gsb_expected_value = (expected);                                                 \
        if (!(gsb_actual_value == gsb_expected_value)) {                                      \
            std::cerr << "CHECK_EQ failed at " << __FILE__ << ":" << __LINE__ << '\n'         \
                      << "  expression: " #actual " == " #expected << '\n';                    \
            return false;                                                                     \
        }                                                                                      \
    } while (0)

struct ManualClock {
    int64_t now_ms = 1'000;

    explicit ManualClock(int64_t initial_ms = 1'000) noexcept : now_ms(initial_ms) {}

    int64_t operator()() const noexcept {
        return now_ms;
    }

    void advance(int64_t delta_ms) noexcept {
        now_ms += delta_ms;
    }
};

std::vector<uint8_t> make_payload(size_t size, uint8_t fill) {
    return std::vector<uint8_t>(size, fill);
}

std::string indexed_key(const char* prefix, size_t index, unsigned int width) {
    std::ostringstream stream;
    stream << prefix << std::setw(static_cast<int>(width)) << std::setfill('0') << index;
    return stream.str();
}

CacheConfig make_small_config(ManualClock& clock, size_t max_pages) {
    CacheConfig config;
    config.page_size = 4096;
    config.min_slot_size = 64;
    config.growth_numerator = 2;
    config.growth_denominator = 1;
    config.max_pages = max_pages;
    config.hot_ratio = 0.20;
    config.warm_ratio = 0.40;
    config.temp_ttl_threshold_ms = 60'000;
    config.clock = [&clock]() -> int64_t { return clock.now_ms; };
    config.rebalance.enabled = true;
    config.rebalance.max_pages_per_cycle = 1;
    config.rebalance.hungry_eviction_threshold = 1;
    config.rebalance.stale_page_age_ms = 1'000;
    config.rebalance.stale_item_age_ms = 1'000;
    config.rebalance.expired_page_ratio = 0.50;
    config.rebalance.stale_page_ratio = 0.50;
    config.rebalance.reclaimable_page_ratio = 0.80;
    return config;
}

CacheConfig make_one_mib_config(ManualClock& clock) {
    CacheConfig config;
    config.page_size = static_cast<size_t>(1024) * 1024;  // 1 MiB
    config.min_slot_size = 256;
    config.growth_numerator = 2;
    config.growth_denominator = 1;
    config.max_pages = 8;
    config.hot_ratio = 0.20;
    config.warm_ratio = 0.40;
    config.temp_ttl_threshold_ms = 60'000;
    config.clock = [&clock]() -> int64_t { return clock.now_ms; };
    config.rebalance.enabled = true;
    config.rebalance.max_pages_per_cycle = 1;
    config.rebalance.hungry_eviction_threshold = 1;
    config.rebalance.stale_page_age_ms = 1'000;
    config.rebalance.stale_item_age_ms = 1'000;
    config.rebalance.expired_page_ratio = 0.50;
    config.rebalance.stale_page_ratio = 0.50;
    config.rebalance.reclaimable_page_ratio = 0.80;
    return config;
}

const ClassStats& first_class(const CacheStats& stats) {
    return stats.classes.front();
}

bool establish_warm_working_set(SlabCache& cache) {
    const std::vector<uint8_t> payload = make_payload(32, 0x31);

    for (size_t index = 0; index < 8; ++index) {
        const std::string key = "warm-" + std::to_string(index);
        GSB_CHECK_EQ(cache.put(key, payload, gsb::slab::NO_TTL_MS), PutStatus::Ok);

        ItemRef first_hit = cache.get(key);
        GSB_CHECK(first_hit);
        GSB_CHECK_EQ(first_hit.hit_count(), 1U);
        ItemRef second_hit = cache.get(key);
        GSB_CHECK(second_hit);
        GSB_CHECK_EQ(second_hit.hit_count(), 2U);
        GSB_CHECK((second_hit.flags() & gsb::slab::ITEM_ACTIVE) != 0U);
    }

    // Twelve inactive HOT entries age the eight active warm candidates through
    // the 20% HOT quota of the first 64-slot class page.
    for (size_t index = 0; index < 12; ++index) {
        const std::string key = "filler-" + std::to_string(index);
        GSB_CHECK_EQ(cache.put(key, payload, gsb::slab::NO_TTL_MS), PutStatus::Ok);
    }

    CacheStats stats = cache.stats();
    const ClassStats& class_zero = first_class(stats);
    GSB_CHECK_EQ(class_zero.hot_items, 12U);
    GSB_CHECK_EQ(class_zero.warm_items, 8U);
    GSB_CHECK_EQ(class_zero.cold_items, 0U);
    GSB_CHECK_EQ(class_zero.hot_to_warm_promotions, 8U);

    for (size_t index = 0; index < 8; ++index) {
        const std::string key = "warm-" + std::to_string(index);
        const auto info = cache.inspect(key);
        GSB_CHECK(info.has_value());
        GSB_CHECK_EQ(info->generation, Generation::Warm);
        GSB_CHECK_EQ(info->flags, 0U);

        ItemRef first = cache.get(key);
        ItemRef second = cache.get(key);
        GSB_CHECK(first && second);
        GSB_CHECK((second.flags() & gsb::slab::ITEM_ACTIVE) != 0U);
    }

    return true;
}

bool test_basic_generations_ttl_and_second_hit_marker() {
    ManualClock clock;
    CacheConfig config = make_small_config(clock, 16);
    config.rebalance.enabled = false;
    SlabCache cache(config);

    const std::vector<uint8_t> short_payload = make_payload(32, 0x11);
    GSB_CHECK_EQ(cache.put("temp-short", short_payload, 30'000), PutStatus::Ok);
    auto temp_info = cache.inspect("temp-short");
    GSB_CHECK(temp_info.has_value());
    GSB_CHECK_EQ(temp_info->generation, Generation::Temp);
    GSB_CHECK_EQ(temp_info->expires_at_ms, 31'000);

    {
        ItemRef first = cache.get("temp-short");
        GSB_CHECK(first);
        GSB_CHECK_EQ(first.hit_count(), 1U);
        GSB_CHECK_EQ((first.flags() & gsb::slab::ITEM_ACTIVE), 0U);
    }
    {
        ItemRef second = cache.get("temp-short");
        GSB_CHECK(second);
        GSB_CHECK_EQ(second.hit_count(), 2U);
        GSB_CHECK((second.flags() & gsb::slab::ITEM_ACTIVE) != 0U);
        GSB_CHECK_EQ(cache.inspect("temp-short")->generation, Generation::Temp);
    }

    clock.advance(30'001);
    GSB_CHECK(!cache.get("temp-short"));
    GSB_CHECK(!cache.inspect("temp-short"));

    const std::vector<uint8_t> long_payload = make_payload(16, 0x22);
    GSB_CHECK_EQ(cache.put("long-lived", long_payload, gsb::slab::NO_TTL_MS),
                 PutStatus::Ok);
    auto hot_info = cache.inspect("long-lived");
    GSB_CHECK(hot_info.has_value());
    GSB_CHECK_EQ(hot_info->generation, Generation::Hot);
    GSB_CHECK_EQ(hot_info->expires_at_ms, gsb::slab::NO_TTL_MS);

    ItemRef first_hit = cache.get("long-lived");
    GSB_CHECK(first_hit);
    GSB_CHECK_EQ(first_hit.hit_count(), 1U);
    GSB_CHECK_EQ((first_hit.flags() & gsb::slab::ITEM_ACTIVE), 0U);
    GSB_CHECK_EQ(cache.inspect("long-lived")->generation, Generation::Hot);

    ItemRef second_hit = cache.get("long-lived");
    GSB_CHECK(second_hit);
    GSB_CHECK((second_hit.flags() & gsb::slab::ITEM_ACTIVE) != 0U);
    GSB_CHECK_EQ(cache.inspect("long-lived")->generation, Generation::Hot);

    GSB_CHECK(cache.erase("long-lived"));
    GSB_CHECK(!cache.erase("long-lived"));
    GSB_CHECK(!cache.get("missing-key"));

    return true;
}

bool test_hot_aging_and_cold_rescue_state_machine() {
    ManualClock clock;
    CacheConfig config = make_small_config(clock, 4);
    SlabCache cache(config);
    GSB_CHECK(establish_warm_working_set(cache));

    const std::vector<uint8_t> payload = make_payload(40, 0x44);
    GSB_CHECK_EQ(cache.put("rescue", payload, gsb::slab::NO_TTL_MS), PutStatus::Ok);

    for (size_t index = 0; index < 12; ++index) {
        GSB_CHECK_EQ(cache.put("age-" + std::to_string(index), payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    auto rescue_before_hits = cache.inspect("rescue");
    GSB_CHECK(rescue_before_hits.has_value());
    GSB_CHECK_EQ(rescue_before_hits->generation, Generation::Cold);

    ItemRef rescue_first = cache.get("rescue");
    ItemRef rescue_second = cache.get("rescue");
    GSB_CHECK(rescue_first && rescue_second);
    GSB_CHECK((rescue_second.flags() & gsb::slab::ITEM_ACTIVE) != 0U);

    // Fill the single 64-slot page and force repeated COLD-tail eviction.
    for (size_t index = 0; index < 256; ++index) {
        GSB_CHECK_EQ(cache.put("pressure-" + std::to_string(index), payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    auto rescue_after = cache.inspect("rescue");
    GSB_CHECK(rescue_after.has_value());
    GSB_CHECK_EQ(rescue_after->generation, Generation::Warm);

    CacheStats stats = cache.stats();
    const ClassStats& class_zero = first_class(stats);
    GSB_CHECK(class_zero.cold_to_warm_rescues >= 1U);
    GSB_CHECK(class_zero.nonexpired_evictions >= 12U);
    GSB_CHECK(!cache.inspect("filler-0").has_value());
    GSB_CHECK(cache.inspect("warm-0").has_value());
    GSB_CHECK_EQ(cache.inspect("warm-0")->generation, Generation::Warm);

    return true;
}

bool test_large_one_shot_cold_scan_does_not_pollute_warm() {
    ManualClock clock;
    const char* count_environment = std::getenv("GSB_SLAB_SCAN_COUNT");
    size_t scan_count = 100'000;
    if (count_environment != nullptr) {
        scan_count = static_cast<size_t>(std::stoull(count_environment));
    }

    CacheConfig config = make_small_config(clock, 2048);
    config.rebalance.enabled = false;
    SlabCache cache(config);
    GSB_CHECK(establish_warm_working_set(cache));

    const std::vector<uint8_t> scan_payload = make_payload(32, 0xAB);
    for (size_t index = 0; index < scan_count; ++index) {
        const std::string key = "scan-" + std::to_string(index);
        GSB_CHECK_EQ(cache.put(key, scan_payload, gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);

        // A one-shot scan performs only one read per key. The second-hit
        // marker therefore never becomes set and no scan entry is promoted.
        ItemRef scanned = cache.get(key);
        GSB_CHECK(scanned);
        GSB_CHECK_EQ(scanned.hit_count(), 1U);
    }

    CacheStats stats = cache.stats();
    const ClassStats& class_zero = first_class(stats);
    GSB_CHECK_EQ(stats.total_items, scan_count + 20U);
    GSB_CHECK_EQ(class_zero.warm_items, 8U);
    GSB_CHECK_EQ(class_zero.hot_items + class_zero.cold_items + class_zero.temp_items,
                 scan_count + 12U);
    GSB_CHECK_EQ(class_zero.nonexpired_evictions, 0U);
    GSB_CHECK_EQ(class_zero.expired_evictions, 0U);

    for (size_t index = 0; index < 8; ++index) {
        const std::string key = "warm-" + std::to_string(index);
        const auto info = cache.inspect(key);
        GSB_CHECK(info.has_value());
        GSB_CHECK_EQ(info->generation, Generation::Warm);
    }

    if (scan_count >= 2U) {
        GSB_CHECK_EQ(cache.inspect("scan-0")->generation, Generation::Cold);
        GSB_CHECK_EQ(cache.inspect("scan-" + std::to_string(scan_count - 1))
                         ->generation,
                     Generation::Hot);
    }

    return true;
}

bool test_one_mib_page_migration_after_workload_size_shift() {
    ManualClock clock(1'000);
    CacheConfig config = make_one_mib_config(clock);
    SlabCache cache(config);

    const size_t donor_class = cache.class_id_for_size(8U + 900U);
    const size_t target_class = cache.class_id_for_size(8U + 1'800U);
    GSB_CHECK_EQ(donor_class, 2U);
    GSB_CHECK_EQ(target_class, 3U);

    const std::vector<uint8_t> old_payload = make_payload(900, 0x11);
    for (size_t index = 0; index < 1'024; ++index) {
        GSB_CHECK_EQ(cache.put(indexed_key("old-", index, 4), old_payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    const std::string donor_key = indexed_key("old-", 0, 4);
    const auto donor_info = cache.inspect(donor_key);
    GSB_CHECK(donor_info.has_value());
    const uint64_t donor_page_id = donor_info->page_id;

    clock.advance(10'000);

    const std::vector<uint8_t> new_payload = make_payload(1'800, 0x22);
    for (size_t index = 0; index < 3'585; ++index) {
        GSB_CHECK_EQ(cache.put(indexed_key("new-", index, 4), new_payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    CacheStats before = cache.stats();
    GSB_CHECK_EQ(before.allocated_pages, 8U);
    GSB_CHECK_EQ(before.classes[donor_class].pages, 1U);
    GSB_CHECK_EQ(before.classes[target_class].pages, 7U);
    GSB_CHECK_EQ(before.classes[target_class].nonexpired_evictions_since_rebalance,
                 1U);

    const RebalanceReport report = cache.rebalance_once();
    GSB_CHECK(report.has_migration());
    GSB_CHECK_EQ(report.migrations.size(), 1U);
    const gsb::slab::PageMigrationRecord& migration = report.migrations.front();
    GSB_CHECK_EQ(migration.page_id, donor_page_id);
    GSB_CHECK_EQ(migration.from_class, donor_class);
    GSB_CHECK_EQ(migration.to_class, target_class);
    GSB_CHECK_EQ(migration.scanned_slots, 1'024U);
    GSB_CHECK_EQ(migration.low_heat_items, 1'024U);
    GSB_CHECK_EQ(migration.expired_items, 0U);
    GSB_CHECK_EQ(migration.pinned_reader_items, 0U);

    CacheStats after = cache.stats();
    GSB_CHECK_EQ(after.migrated_pages, 1U);
    GSB_CHECK_EQ(after.classes[donor_class].pages, 0U);
    GSB_CHECK_EQ(after.classes[donor_class].hot_items +
                     after.classes[donor_class].warm_items +
                     after.classes[donor_class].cold_items +
                     after.classes[donor_class].temp_items,
                 0U);
    GSB_CHECK_EQ(after.classes[target_class].pages, 8U);
    const std::vector<uint64_t>& target_page_ids =
        after.classes[target_class].page_ids;
    GSB_CHECK(std::find(target_page_ids.begin(), target_page_ids.end(),
                        donor_page_id) != target_page_ids.end());
    GSB_CHECK(!cache.inspect(donor_key).has_value());

    const std::vector<uint8_t> after_payload = make_payload(1'800, 0x33);
    for (size_t index = 0; index < 100; ++index) {
        GSB_CHECK_EQ(cache.put(indexed_key("after-", index, 3), after_payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }
    const auto moved_slot_info = cache.inspect("after-000");
    GSB_CHECK(moved_slot_info.has_value());
    GSB_CHECK_EQ(moved_slot_info->class_id, target_class);
    GSB_CHECK_EQ(moved_slot_info->page_id, donor_page_id);

    return true;
}

bool test_active_reference_prevents_dangling_after_page_reuse() {
    ManualClock clock(1'000);
    CacheConfig config = make_small_config(clock, 6);
    SlabCache cache(config);

    const std::vector<uint8_t> old_payload = make_payload(40, 0x5A);
    for (size_t index = 0; index < 64; ++index) {
        GSB_CHECK_EQ(cache.put(indexed_key("old-", index, 3), old_payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    const std::string pinned_key = indexed_key("old-", 0, 3);
    ItemRef reader = cache.get(pinned_key);
    GSB_CHECK(reader);
    ItemRef copied_reader = reader;
    GSB_CHECK_EQ(reader.ref_count(), 3);

    const auto pinned_info = cache.inspect(pinned_key);
    GSB_CHECK(pinned_info.has_value());
    const uint64_t pinned_page_id = pinned_info->page_id;

    clock.advance(10'000);

    const std::vector<uint8_t> new_payload = make_payload(100, 0x77);
    for (size_t index = 0; index < 161; ++index) {
        GSB_CHECK_EQ(cache.put(indexed_key("new-", index, 3), new_payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    const RebalanceReport report = cache.rebalance_once();
    GSB_CHECK(report.has_migration());
    const gsb::slab::PageMigrationRecord& migration = report.migrations.front();
    GSB_CHECK_EQ(migration.page_id, pinned_page_id);
    GSB_CHECK_EQ(migration.from_class, 0U);
    GSB_CHECK_EQ(migration.to_class, 1U);
    GSB_CHECK_EQ(migration.pinned_reader_items, 1U);

    GSB_CHECK(reader);
    GSB_CHECK(copied_reader);
    GSB_CHECK_EQ(reader.key(), pinned_key);
    const std::vector<uint8_t> reader_value = reader.value();
    GSB_CHECK_EQ(reader_value.size(), old_payload.size());
    GSB_CHECK(std::all_of(reader_value.begin(), reader_value.end(),
                          [](uint8_t byte) { return byte == 0x5AU; }));
    GSB_CHECK(copied_reader.value() == old_payload);
    GSB_CHECK(!cache.inspect(pinned_key).has_value());

    // Force many slot reuses in the reformatted target page and class.
    const std::vector<uint8_t> stress_payload = make_payload(100, 0x99);
    for (size_t index = 0; index < 500; ++index) {
        GSB_CHECK_EQ(cache.put(indexed_key("stress-", index, 4), stress_payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    GSB_CHECK(reader);
    GSB_CHECK_EQ(reader.value(), old_payload);
    copied_reader.reset();
    GSB_CHECK_EQ(reader.ref_count(), 1);
    reader.reset();
    GSB_CHECK(!reader);

    CacheStats stats = cache.stats();
    GSB_CHECK_EQ(stats.classes[0].pages, 0U);
    GSB_CHECK_EQ(stats.classes[1].pages, 6U);
    GSB_CHECK(std::find(stats.classes[1].page_ids.begin(),
                        stats.classes[1].page_ids.end(),
                        pinned_page_id) != stats.classes[1].page_ids.end());

    return true;
}

bool test_background_rebalancer_migrates_pressure_page() {
    std::atomic<int64_t> virtual_now{1'000};
    ManualClock placeholder_clock;
    CacheConfig config = make_small_config(placeholder_clock, 6);
    config.clock = [&virtual_now]() -> int64_t {
        return virtual_now.load(std::memory_order_acquire);
    };
    config.rebalance.max_pages_per_cycle = 1;

    SlabCache cache(config);
    const std::vector<uint8_t> old_payload = make_payload(40, 0x61);
    for (size_t index = 0; index < 64; ++index) {
        GSB_CHECK_EQ(cache.put(indexed_key("bg-old-", index, 3), old_payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    virtual_now.store(10'000, std::memory_order_release);
    const std::vector<uint8_t> new_payload = make_payload(100, 0x62);
    for (size_t index = 0; index < 161; ++index) {
        GSB_CHECK_EQ(cache.put(indexed_key("bg-new-", index, 3), new_payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    cache.start_background(5);
    GSB_CHECK(cache.background_running());

    bool migrated = false;
    for (size_t attempt = 0; attempt < 200; ++attempt) {
        if (cache.stats().migrated_pages >= 1U) {
            migrated = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    cache.stop_background();
    GSB_CHECK(!cache.background_running());
    GSB_CHECK(migrated);
    return true;
}

bool test_concurrent_read_write_safety() {
    ManualClock clock;
    CacheConfig config = make_small_config(clock, 64);
    config.rebalance.enabled = false;
    SlabCache cache(config);

    constexpr size_t key_count = 128;
    const std::vector<uint8_t> payload = make_payload(64, 0x77);
    for (size_t index = 0; index < key_count; ++index) {
        GSB_CHECK_EQ(cache.put("conc-" + std::to_string(index), payload,
                               gsb::slab::NO_TTL_MS),
                     PutStatus::Ok);
    }

    std::atomic<size_t> errors{0};
    std::vector<std::thread> workers;
    for (unsigned int thread_id = 0; thread_id < 8U; ++thread_id) {
        workers.emplace_back([&cache, &payload, &errors, key_count, thread_id]() {
            for (size_t iteration = 0; iteration < 2'000; ++iteration) {
                const size_t key_index =
                    (iteration + static_cast<size_t>(thread_id)) % key_count;
                const std::string key = "conc-" + std::to_string(key_index);
                if (iteration % 3U == 0U) {
                    if (cache.put(key, payload, gsb::slab::NO_TTL_MS) !=
                        PutStatus::Ok) {
                        errors.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    ItemRef reference = cache.get(key);
                    if (!reference) {
                        errors.fetch_add(1, std::memory_order_relaxed);
                    } else if (reference.value().size() != payload.size()) {
                        errors.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        });
    }

    for (std::thread& worker : workers) {
        worker.join();
    }

    GSB_CHECK_EQ(errors.load(std::memory_order_acquire), 0U);
    const CacheStats stats = cache.stats();
    GSB_CHECK_EQ(stats.total_items, key_count);
    return true;
}

struct TestCase {
    const char* name;
    bool (*function)();
};

}  // namespace

int main() {
    const std::vector<TestCase> tests = {
        {"basic-generations-ttl", test_basic_generations_ttl_and_second_hit_marker},
        {"hot-aging-cold-rescue", test_hot_aging_and_cold_rescue_state_machine},
        {"large-cold-scan-warm-isolation",
         test_large_one_shot_cold_scan_does_not_pollute_warm},
        {"one-mib-page-migration", test_one_mib_page_migration_after_workload_size_shift},
        {"active-reference-no-dangling",
         test_active_reference_prevents_dangling_after_page_reuse},
        {"background-rebalancer", test_background_rebalancer_migrates_pressure_page},
        {"concurrent-read-write", test_concurrent_read_write_safety},
    };

    int failures = 0;
    for (const TestCase& test : tests) {
        std::cout << "\n[RUN] " << test.name << '\n';
        const bool passed = test.function();
        if (passed) {
            std::cout << "[PASS] " << test.name << '\n';
        } else {
            ++failures;
            ++g_failure_count;
            std::cout << "[FAIL] " << test.name << '\n';
        }
    }

    std::cout << "\n" << (tests.size() - static_cast<size_t>(failures)) << " / "
              << tests.size() << " tests passed\n";
    return failures == 0 ? 0 : 1;
}
