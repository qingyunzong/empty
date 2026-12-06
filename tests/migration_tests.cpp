#include "vmig/bitmap.hpp"
#include "vmig/engine.hpp"
#include "vmig/rate.hpp"
#include "vmig/sha256.hpp"
#include "vmig/verify.hpp"
#include "vmig/workload.hpp"

#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

std::atomic<int> g_failures{0};

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::cerr << "[CHECK-FAILED] " << __FILE__ << ':' << __LINE__       \
                      << " condition: " #condition << '\n';                     \
            g_failures.fetch_add(1, std::memory_order_relaxed);                 \
        }                                                                       \
    } while (0)

#define CHECK_EQ(actual, expected) CHECK((actual) == (expected))

#define REQUIRE(condition)                                                      \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::cerr << "[REQUIRE-FAILED] " << __FILE__ << ':' << __LINE__    \
                      << " condition: " #condition << '\n';                     \
            g_failures.fetch_add(1, std::memory_order_relaxed);                 \
            throw std::runtime_error("required migration test condition failed");\
        }                                                                       \
    } while (0)

int hexNibble(char value) {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

std::array<std::uint8_t, vmig::kSha256DigestSize> parseDigest(const char* hex) {
    std::array<std::uint8_t, vmig::kSha256DigestSize> digest{};
    for (std::size_t i = 0; i < digest.size(); ++i) {
        const int high = hexNibble(hex[2U * i]);
        const int low = hexNibble(hex[2U * i + 1U]);
        digest[i] = static_cast<std::uint8_t>((high << 4) | low);
    }
    return digest;
}

void runTest(const char* name, void (*test_function)()) {
    std::cout << "[ RUN      ] " << name << '\n';
    const int before = g_failures.load(std::memory_order_relaxed);
    try {
        test_function();
    } catch (const std::exception& error) {
        std::cerr << "[ ERROR    ] " << name << ": " << error.what() << '\n';
        g_failures.fetch_add(1, std::memory_order_relaxed);
    }
    const int after = g_failures.load(std::memory_order_relaxed);
    std::cout << "[ " << (after == before ? "PASSED" : "FAILED") << " ] "
              << name << '\n';
}

void testSha256KnownVectors() {
    const auto empty_digest = parseDigest(
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const auto abc_digest = parseDigest(
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    CHECK(vmig::Sha256::hashString("") == empty_digest);
    CHECK(vmig::Sha256::hashString("abc") == abc_digest);
}

void testBitmapDoubleBufferAndEma() {
    vmig::DirtyBitmapDoubleBuffer dirty(64);
    dirty.markDirty(0);
    dirty.markDirty(1);
    dirty.markDirty(63);

    std::vector<vmig::PageId> first = dirty.snapshotAndClear();
    CHECK(first == (std::vector<vmig::PageId>{0, 1, 63}));

    dirty.markDirty(1);
    dirty.markDirty(2);
    std::vector<vmig::PageId> second = dirty.snapshotAndClear();
    CHECK(second == (std::vector<vmig::PageId>{1, 2}));

    vmig::Bitmap received(16);
    received.set(3);
    received.set(15);
    CHECK(received.test(3));
    CHECK(received.test(15));
    CHECK(!received.test(4));
    CHECK_EQ(received.count(), 2U);
    CHECK(!received.allSet());

    vmig::EmaRateEstimator rate(0.5);
    rate.addRateSample(100.0);
    rate.addRateSample(200.0);
    CHECK(rate.rateBytesPerSecond() > 149.999 &&
          rate.rateBytesPerSecond() < 150.001);

    const auto estimated = vmig::DowntimeEstimator::estimate(
        4096, 100.0, std::chrono::nanoseconds::zero());
    CHECK(estimated > std::chrono::seconds(40));
    CHECK(estimated < std::chrono::seconds(41));
    CHECK(vmig::DowntimeEstimator::withinBudget(
        4096, 100.0, std::chrono::nanoseconds::zero(),
        std::chrono::seconds(42)));
}

void testZeroPageDetection() {
    vmig::GuestMemory memory(4, vmig::kDefaultPageSize);
    memory.fillPattern(0x123456789ABCDEF0ULL);
    memory.zeroPage(2);

    vmig::PageFrame zero_frame;
    REQUIRE(memory.readFrame(2, zero_frame));
    CHECK(zero_frame.zero_page);
    CHECK(zero_frame.data.empty());
    CHECK(memory.isZeroPage(2));
    CHECK(!memory.isZeroPage(0));

    vmig::TargetMemory target(4, vmig::kDefaultPageSize);
    REQUIRE(target.deliver(zero_frame) == vmig::TargetMemory::DeliverResult::Delivered);
    CHECK(target.isReceived(2));
    CHECK(target.memory().isZeroPage(2));
}

void testSchedulerPriorityAndLateDedup() {
    constexpr std::size_t page_count = 8;
    vmig::GuestMemory source(page_count, vmig::kDefaultPageSize);
    vmig::TargetMemory target(page_count, vmig::kDefaultPageSize);
    source.fillPattern(0x1111222233334444ULL);

    vmig::PostCopyScheduler scheduler(source, target, std::chrono::seconds(1));

    // Duplicate fault for page 5 is coalesced before the dispatcher starts.
    scheduler.queueFault(5);
    scheduler.queueFault(5);
    scheduler.start();

    REQUIRE(scheduler.waitForCompletion(std::chrono::seconds(5)));
    scheduler.stop();

    const std::vector<vmig::PageId> order = scheduler.deliveryOrder();
    const std::vector<vmig::PageId> expected_order = {5, 0, 1, 2, 3, 4, 6, 7};
    CHECK(order == expected_order);

    const auto stats = scheduler.stats();
    CHECK_EQ(stats.high_requests, 2U);
    CHECK_EQ(stats.duplicate_fault_requests, 1U);
    CHECK_EQ(stats.high_pages_served, 1U);
    CHECK_EQ(stats.background_pages_served, 7U);

    vmig::PageFrame stale_frame;
    REQUIRE(source.readFrame(3, stale_frame));
    REQUIRE(!stale_frame.zero_page);
    stale_frame.data[0] = static_cast<std::uint8_t>(stale_frame.data[0] ^ 0xFFU);

    CHECK(!scheduler.injectLateBackgroundFrame(stale_frame));
    CHECK(scheduler.stats().late_background_discarded >= 2U);

    const vmig::VerificationReport report = vmig::verifyAllPages(source, target.memory());
    CHECK(report.ok);
    CHECK_EQ(report.mismatched_pages, 0U);
}

void testPostCopyHighConcurrencyFaults() {
    constexpr std::size_t page_count = 256;
    vmig::GuestMemory source(page_count, vmig::kDefaultPageSize);
    vmig::TargetMemory target(page_count, vmig::kDefaultPageSize);
    source.fillPattern(0x2222333344445555ULL);

    // Simulate a partial Pre-Copy baseline: pages 0..63 are already present.
    for (vmig::PageId page = 0; page < 64; ++page) {
        vmig::PageFrame frame;
        REQUIRE(source.readFrame(page, frame));
        REQUIRE(target.deliver(frame) == vmig::TargetMemory::DeliverResult::Delivered);
    }

    vmig::PostCopyScheduler scheduler(
        source, target, std::chrono::seconds(5), std::chrono::microseconds(250));
    scheduler.start();

    std::atomic<bool> fault_gate{false};
    vmig::FaultWorkloadConfig fault_config;
    fault_config.thread_count = 16;
    fault_config.requests_per_thread = 200;
    fault_config.first_page = 64;
    fault_config.last_page = static_cast<vmig::PageId>(page_count);
    fault_config.seed = 0xCA7C0123456789ABULL;
    fault_config.fault_timeout = std::chrono::seconds(5);
    fault_config.start_gate = &fault_gate;
    vmig::ConcurrentPageFaultGenerator faults(scheduler, target, fault_config);
    faults.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    fault_gate.store(true, std::memory_order_release);

    std::thread late_packet_injector([&]() {
        for (int attempt = 0; attempt < 5000 && !target.isReceived(100); ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (target.isReceived(100)) {
            vmig::PageFrame stale_frame;
            if (source.readFrame(100, stale_frame) && !stale_frame.zero_page &&
                !stale_frame.data.empty()) {
                stale_frame.data[0] =
                    static_cast<std::uint8_t>(stale_frame.data[0] ^ 0xA5U);
                const bool accepted = scheduler.injectLateBackgroundFrame(stale_frame);
                CHECK(!accepted);
            }
        }
    });

    faults.join();
    late_packet_injector.join();

    CHECK_EQ(faults.timedOutFaults(), 0U);
    CHECK(faults.successfulFaults() > 0U);

    REQUIRE(scheduler.waitForCompletion(std::chrono::seconds(10)));
    scheduler.stop();

    const auto stats = scheduler.stats();
    CHECK(stats.high_requests > 0U);
    CHECK(stats.high_requests >= 8U);
    CHECK(stats.late_background_discarded > 0U);
    CHECK_EQ(stats.fault_timeouts, 0U);
    CHECK(target.allReceived());

    const vmig::VerificationReport report = vmig::verifyAllPages(source, target.memory());
    CHECK(report.ok);
    CHECK_EQ(report.matched_pages, page_count);
    CHECK_EQ(report.mismatched_pages, 0U);
    CHECK(report.full_memory_digest_match);
    std::cout << "[INFO     ] postcopy faults requests=" << stats.high_requests
              << " duplicates=" << stats.duplicate_fault_requests
              << " high=" << stats.high_pages_served
              << " background=" << stats.background_pages_served
              << " late_discarded=" << stats.late_background_discarded << '\n';
}

void testMidPreCopySwitchToPostCopy() {
    vmig::MigrationConfig config;
    config.page_count = 128;
    config.page_size = vmig::kDefaultPageSize;
    config.initial_bandwidth_bytes_per_second = 4.0 * 1024.0 * 1024.0;
    config.max_downtime = std::chrono::milliseconds(1000);
    config.max_precopy_rounds = 4;
    config.auto_converge = true;
    config.switch_after_initial_pages = 24;
    config.fault_timeout = std::chrono::seconds(5);
    config.postcopy_completion_timeout = std::chrono::seconds(10);
    config.postcopy_page_delay = std::chrono::microseconds(100);

    vmig::MigrationEngine engine(config);
    engine.sourceMemory().fillPattern(0x3333444455556666ULL);

    vmig::GuestWriterConfig writer_config;
    writer_config.thread_count = 4;
    writer_config.hot_page_count = 4;
    writer_config.written_page_limit = 32;
    writer_config.seed = 0x3333444455556667ULL;
    vmig::ConcurrentGuestWriter writer(
        engine.sourceMemory(), engine.dirtyBitmap(),
        &engine.throttleGate(), writer_config);
    writer.start();

    vmig::MigrationResult pre_copy = engine.runPreCopy(&writer);
    REQUIRE(pre_copy.ok);
    REQUIRE(pre_copy.phase == vmig::Phase::PostCopy);
    CHECK_EQ(pre_copy.stats.initial_pages_sent, 24U);
    CHECK(writer.writeCount() > 0U);
    CHECK(engine.targetMemory().receivedCount() >= 24U);

    vmig::PostCopyScheduler& scheduler =
        engine.startPostCopy(std::chrono::seconds(5));

    vmig::FaultWorkloadConfig fault_config;
    fault_config.thread_count = 12;
    fault_config.requests_per_thread = 100;
    fault_config.first_page = 32;
    fault_config.last_page = 128;
    fault_config.seed = 0x3333444455556668ULL;
    fault_config.fault_timeout = std::chrono::seconds(5);
    vmig::ConcurrentPageFaultGenerator faults(
        scheduler, engine.targetMemory(), fault_config);
    faults.start();

    std::thread late_packet_injector([&]() {
        for (int attempt = 0; attempt < 5000 && !engine.targetMemory().isReceived(64);
             ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (engine.targetMemory().isReceived(64)) {
            vmig::PageFrame stale_frame;
            if (engine.sourceMemory().readFrame(64, stale_frame) &&
                !stale_frame.zero_page && !stale_frame.data.empty()) {
                stale_frame.data[0] =
                    static_cast<std::uint8_t>(stale_frame.data[0] ^ 0x5AU);
                const bool accepted = scheduler.injectLateBackgroundFrame(stale_frame);
                CHECK(!accepted);
            }
        }
    });

    faults.join();
    late_packet_injector.join();
    CHECK_EQ(faults.timedOutFaults(), 0U);

    vmig::MigrationResult post_copy = engine.completePostCopy();
    REQUIRE(post_copy.ok);
    CHECK_EQ(post_copy.phase, vmig::Phase::Completed);
    CHECK(post_copy.verification.ok);
    CHECK_EQ(post_copy.verification.mismatched_pages, 0U);
    CHECK(engine.targetMemory().allReceived());
    CHECK_EQ(post_copy.stats.postcopy_fault_timeouts, 0U);
    CHECK(post_copy.stats.postcopy_late_background_discarded > 0U);
}

void testAutoConvergeHighDirtyRate() {
    vmig::MigrationConfig config;
    config.page_count = 128;
    config.page_size = vmig::kDefaultPageSize;
    config.initial_bandwidth_bytes_per_second = 16.0 * 1024.0 * 1024.0;
    config.ema_alpha = 0.35;
    config.max_downtime = std::chrono::milliseconds(8);
    config.stop_copy_overhead = std::chrono::milliseconds(1);
    config.max_precopy_rounds = 32;
    config.auto_converge = true;
    config.throttle_page_delays = {
        std::chrono::nanoseconds::zero(),
        std::chrono::milliseconds{1},
        std::chrono::milliseconds{5},
        std::chrono::milliseconds{20},
        std::chrono::milliseconds{80}
    };

    vmig::MigrationEngine engine(config);
    engine.sourceMemory().fillPattern(0x4444555566667777ULL);

    vmig::GuestWriterConfig writer_config;
    writer_config.thread_count = 4;
    writer_config.hot_page_count = 2;
    writer_config.seed = 0x4444555566667778ULL;
    vmig::ConcurrentGuestWriter writer(
        engine.sourceMemory(), engine.dirtyBitmap(),
        &engine.throttleGate(), writer_config);
    writer.start();

    const auto started = std::chrono::steady_clock::now();
    vmig::MigrationResult result = engine.runPreCopy(&writer);
    const auto wall_elapsed = std::chrono::steady_clock::now() - started;
    writer.stop();

    REQUIRE(result.ok);
    CHECK_EQ(result.phase, vmig::Phase::Completed);
    CHECK(result.stats.auto_converge_triggered);
    CHECK(result.stats.throttle_step_events > 0U);
    CHECK(result.stats.max_throttle_level >= 1);
    CHECK(result.stats.precopy_rounds >= 2U);
    CHECK(result.stats.measured_dirty_bytes_per_second > 0.0);
    CHECK(result.stats.measured_link_bytes_per_second > 0.0);
    CHECK(result.verification.ok);
    CHECK_EQ(result.verification.mismatched_pages, 0U);
    CHECK(engine.targetMemory().allReceived());
    CHECK(wall_elapsed < std::chrono::seconds(20));

    std::cout << "[INFO     ] auto-converge rounds="
              << result.stats.precopy_rounds
              << " max_level=" << result.stats.max_throttle_level
              << " dirty_bps=" << result.stats.measured_dirty_bytes_per_second
              << " link_bps=" << result.stats.measured_link_bytes_per_second << '\n';
}

void testFullMemorySha256Migration() {
    vmig::MigrationConfig config;
    config.page_count = 512;
    config.page_size = vmig::kDefaultPageSize;
    config.initial_bandwidth_bytes_per_second = 128.0 * 1024.0 * 1024.0;
    config.max_downtime = std::chrono::milliseconds(100);
    config.max_precopy_rounds = 8;
    config.auto_converge = false;

    vmig::MigrationEngine engine(config);
    engine.sourceMemory().fillPattern(0x5555666677778888ULL);

    vmig::GuestWriterConfig writer_config;
    writer_config.thread_count = 8;
    writer_config.hot_page_count = 8;
    writer_config.seed = 0x5555666677778889ULL;
    vmig::ConcurrentGuestWriter writer(
        engine.sourceMemory(), engine.dirtyBitmap(),
        &engine.throttleGate(), writer_config);
    writer.start();

    vmig::MigrationResult result = engine.runPreCopy(&writer);
    writer.stop();

    REQUIRE(result.ok);
    CHECK_EQ(result.phase, vmig::Phase::Completed);
    CHECK_EQ(result.verification.page_count, 512U);
    CHECK_EQ(result.verification.matched_pages, 512U);
    CHECK_EQ(result.verification.mismatched_pages, 0U);
    CHECK(result.verification.full_memory_digest_match);
    CHECK(engine.targetMemory().allReceived());

    for (vmig::PageId page = 0; page < 512; ++page) {
        CHECK(engine.sourceMemory().sha256Page(page) ==
              engine.targetMemory().memory().sha256Page(page));
    }
}

void testZeroPageCompressionMigration() {
    vmig::MigrationConfig config;
    config.page_count = 16;
    config.page_size = vmig::kDefaultPageSize;
    config.initial_bandwidth_bytes_per_second = 1024.0 * 1024.0 * 1024.0;
    config.max_downtime = std::chrono::milliseconds(1);

    vmig::MigrationEngine engine(config);
    engine.sourceMemory().fillPattern(0x6666777788889999ULL);
    engine.sourceMemory().zeroPage(3);
    engine.sourceMemory().zeroPage(7);

    vmig::MigrationResult result = engine.runPreCopy(nullptr);
    REQUIRE(result.ok);
    CHECK_EQ(result.phase, vmig::Phase::Completed);
    CHECK_EQ(result.stats.initial_zero_pages, 2U);
    CHECK(result.stats.zero_pages_compressed >= 2U);
    CHECK(result.verification.ok);
    CHECK_EQ(result.verification.mismatched_pages, 0U);
    CHECK(engine.targetMemory().memory().isZeroPage(3));
    CHECK(engine.targetMemory().memory().isZeroPage(7));
}

} // namespace

int main() {
    runTest("sha256-known-vectors", testSha256KnownVectors);
    runTest("dirty-double-buffer-and-ema", testBitmapDoubleBufferAndEma);
    runTest("zero-page-detection", testZeroPageDetection);
    runTest("scheduler-priority-and-late-dedup", testSchedulerPriorityAndLateDedup);
    runTest("postcopy-high-concurrency-faults", testPostCopyHighConcurrencyFaults);
    runTest("mid-precopy-switch-to-postcopy", testMidPreCopySwitchToPostCopy);
    runTest("auto-converge-high-dirty-rate", testAutoConvergeHighDirtyRate);
    runTest("full-memory-sha256-migration", testFullMemorySha256Migration);
    runTest("zero-page-compression-migration", testZeroPageCompressionMigration);

    const int failures = g_failures.load(std::memory_order_relaxed);
    std::cout << (failures == 0 ? "ALL TESTS PASSED\n"
                                : "TESTS FAILED: " + std::to_string(failures) + '\n');
    return failures == 0 ? 0 : 1;
}
