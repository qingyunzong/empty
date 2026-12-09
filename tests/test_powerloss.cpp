#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>
#include <vector>

#include "segment_journal/journal.hpp"
#include "segment_journal/sim_block_device.hpp"
#include "test_helpers.hpp"

using namespace sj;
using namespace sj_test;

namespace {

struct TrialConfig {
    uint32_t writers;
    uint32_t records_per_writer;
    uint32_t crash_interval_us_min;
    uint32_t crash_interval_us_max;
    uint32_t flush_interval_us;
    uint32_t torn_permille;
    bool crash;
};

struct TrialStats {
    uint64_t epochs = 0;
    uint64_t crash_epochs = 0;
    uint64_t recovered_records = 0;
    uint64_t reserved_total = 0;
};

struct EpochReport {
    RecoveryResult recovery;
    uint64_t replayed;
    uint64_t reserved;
};

// 单个 epoch：格式化后并发写入/刷盘，随机时刻突发掉电，随后冷启动恢复。
EpochReport run_epoch(SimBlockDevice& device,
                      const JournalOptions& options,
                      const TrialConfig& config,
                      uint64_t seed) {
    device.reset(seed);
    Journal journal = Journal::format(device, options);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reserved{0};

    auto writer = [&](uint32_t writer_id) {
        std::mt19937_64 rng(seed * 1000003ULL + writer_id * 97ULL + 11);
        for (uint32_t i = 0; i < config.records_per_writer; ++i) {
            if (stop.load(std::memory_order_relaxed)) {
                return;
            }
            uint32_t payload_len =
                1 + static_cast<uint32_t>(rng() % journal.max_payload());
            auto reservation = journal.reserve();
            if (!reservation.has_value()) {
                return;  // 容量在崩溃前被写满
            }
            reserved.fetch_add(1, std::memory_order_relaxed);
            const uint64_t seq = reservation->seq;
            std::vector<uint8_t> payload =
                expected_payload(seq, payload_len);
            std::copy(payload.begin(), payload.end(),
                      reservation->payload_buffer.begin());

            // 随机在拷贝与提交之间停留，放大“慢线程制造空洞”的窗口。
            if ((rng() & 7ULL) == 0) {
                std::this_thread::yield();
            }
            journal.commit(*reservation, payload_len);
        }
    };

    auto flusher = [&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            try {
                journal.flush();
            } catch (const JournalError&) {
                return;  // 掉电/撕裂：刷盘线程退出
            }
            std::this_thread::sleep_for(
                std::chrono::microseconds(config.flush_interval_us));
        }
        try {
            journal.flush();
        } catch (const JournalError&) {
        }
    };

    std::vector<std::thread> writers;
    for (uint32_t i = 0; i < config.writers; ++i) {
        writers.emplace_back(writer, i);
    }
    std::thread flusher_thread(flusher);

    if (config.crash) {
        std::mt19937_64 crash_rng(seed ^ 0xabcdef0123456789ULL);
        uint32_t wait_us = config.crash_interval_us_min +
                           static_cast<uint32_t>(
                               crash_rng() % (config.crash_interval_us_max -
                                              config.crash_interval_us_min));
        std::this_thread::sleep_for(std::chrono::microseconds(wait_us));
        device.set_torn_probability(config.torn_permille);
        device.lose_power();
        stop.store(true, std::memory_order_relaxed);
    }

    for (auto& thread : writers) {
        thread.join();
    }
    // 无崩溃 epoch：所有 writer 正常结束后通知刷盘线程退出，避免其空转悬挂。
    stop.store(true, std::memory_order_relaxed);
    flusher_thread.join();

    if (config.crash) {
        device.set_torn_probability(0);
        device.power_cycle();
    }

    PrefixValidator validator{.max_payload = options.slot_stride};
    RecoveryResult result = Journal::recover(device, std::ref(validator));

    // 核心不变量：恢复出的必须是 seq=0..N-1 的严格连续前缀。
    SJ_CHECK(validator.next == result.committed_records);
    SJ_CHECK(result.committed_records <=
             reserved.load(std::memory_order_relaxed));

    // 截断点之后介质必须全零：高偏移孤儿记录不得残留。
    if (result.committed_records < journal.capacity_slots()) {
        const uint64_t segment_stride =
            kSegmentHeaderSize +
            static_cast<uint64_t>(options.slots_per_segment) *
                options.slot_stride;
        const uint64_t truncate_segment =
            result.committed_records / options.slots_per_segment;
        const uint64_t in_segment =
            result.committed_records % options.slots_per_segment;
        uint64_t tail_offset =
            kSuperBlockSize + truncate_segment * segment_stride +
            kSegmentHeaderSize +
            in_segment * options.slot_stride;
        const uint64_t tail_len = device.capacity() - tail_offset;
        SJ_CHECK(device.durable_range_is_zero(tail_offset, tail_len));
    }

    return EpochReport{.recovery = result,
                       .replayed = validator.next,
                       .reserved = reserved.load()};
}

TrialConfig make_config(uint64_t seed, bool force_no_crash) {
    std::mt19937_64 rng(seed);
    TrialConfig config{};
    config.writers = 2 + static_cast<uint32_t>(rng() % 6);
    config.records_per_writer = 60 + static_cast<uint32_t>(rng() % 140);
    config.crash_interval_us_min = 500;
    config.crash_interval_us_max = 6000;
    config.flush_interval_us = 200 + static_cast<uint32_t>(rng() % 800);
    config.torn_permille =
        static_cast<uint32_t>(rng() % 400);  // 0..39.9% 页撕裂概率
    config.crash = !force_no_crash && (rng() % 100) < 85;
    return config;
}

}  // namespace

int main(int argc, char** argv) {
    uint32_t trials = 60;
    if (argc >= 2) {
        trials = static_cast<uint32_t>(std::strtoul(argv[1], nullptr, 10));
    }

    const JournalOptions options{.slots_per_segment = 16,
                                 .segment_count = 64,
                                 .slot_stride = 256};
    SimOptions sim{};
    sim.capacity =
        SimBlockDevice::required_bytes(Journal::required_bytes(options));
    sim.rng_seed = 0x1234567;
    SimBlockDevice device(sim);

    TrialStats totals;
    uint32_t clean_epochs = 0;

    for (uint32_t trial = 0; trial < trials; ++trial) {
        const uint64_t seed = 0x9e3779b9ULL + trial * 0x100000001b3ULL;
        const bool force_clean = (trial % 15 == 14);
        TrialConfig config = make_config(seed, force_clean);
        try {
            EpochReport report =
                run_epoch(device, options, config, seed);
            ++totals.epochs;
            totals.crash_epochs += config.crash ? 1 : 0;
            totals.recovered_records += report.replayed;
            totals.reserved_total += report.reserved;
            if (!config.crash) {
                ++clean_epochs;
                // 无掉电 epoch：所有已预留记录最终都应被刷盘并恢复。
                SJ_CHECK(report.replayed == report.reserved);
                SJ_CHECK(!report.recovery.hole_detected);
            }
        } catch (const std::exception& ex) {
            std::printf("[ FAIL ] trial %u (seed %llu): %s\n", trial,
                        static_cast<unsigned long long>(seed), ex.what());
            return 1;
        }
    }

    // 额外的长周期无崩溃并发压测，专门暴露数据竞争（配合 TSan）。
    {
        TrialConfig clean{};
        clean.writers = 8;
        clean.records_per_writer = 300;
        clean.flush_interval_us = 100;
        clean.crash = false;
        EpochReport report = run_epoch(device, options, clean,
                                       0xdeadbeefULL);
        SJ_CHECK(report.replayed == report.reserved);
        SJ_CHECK(!report.recovery.hole_detected);
        ++totals.epochs;
        totals.recovered_records += report.replayed;
        totals.reserved_total += report.reserved;
        ++clean_epochs;
    }

    std::printf(
        "power-loss trials: %u epochs (%u crashes, %u clean), "
        "recovered %llu / reserved %llu records, 100%% prefix consistency\n",
        trials, static_cast<uint32_t>(totals.crash_epochs), clean_epochs,
        static_cast<unsigned long long>(totals.recovered_records),
        static_cast<unsigned long long>(totals.reserved_total));
    return 0;
}
