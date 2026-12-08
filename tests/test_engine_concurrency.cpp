#include "sb/sequence_wal_engine.hpp"

#include "sb_test_util.hpp"
#include "test_temp_path.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace sb;
using namespace std::chrono_literals;

void test_reader_never_observes_sequence_hole() {
    SequenceBarrier barrier;
    VersionedMemTable table;
    OrderedWalLog wal(std::make_unique<MemoryWalSink>());

    const Sequence slow_sequence = barrier.allocate();
    const Sequence fast_second = barrier.allocate();
    const Sequence fast_third = barrier.allocate();

    std::atomic<bool> release_slow{false};
    std::atomic<bool> stop_reader{false};
    std::atomic<bool> violation{false};
    std::atomic<long long> snapshots_checked{0};

    std::thread slow_writer([&] {
        WalRecord record = make_put_record(slow_sequence, "key-1", "value-1");
        wal.append(record);
        table.append(record);

        while (!release_slow.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(1ms);
        }
        barrier.publish(slow_sequence);
    });

    std::thread reader([&] {
        while (!stop_reader.load(std::memory_order_relaxed)) {
            const Sequence snapshot = barrier.visible();
            const auto state = table.materialize(snapshot);
            ++snapshots_checked;

            if (snapshot < slow_sequence &&
                (state.find("key-1") != state.end() ||
                 state.find("key-2") != state.end() ||
                 state.find("key-3") != state.end())) {
                violation.store(true, std::memory_order_release);
            }

            if (snapshot >= fast_third) {
                if (state.at("key-1") != "value-1" ||
                    state.at("key-2") != "value-2" ||
                    state.at("key-3") != "value-3") {
                    violation.store(true, std::memory_order_release);
                }
            }

            std::this_thread::yield();
        }
    });

    WalRecord second = make_put_record(fast_second, "key-2", "value-2");
    wal.append(second);
    table.append(second);
    barrier.publish(fast_second);

    WalRecord third = make_put_record(fast_third, "key-3", "value-3");
    wal.append(third);
    table.append(third);
    barrier.publish(fast_third);

    std::this_thread::sleep_for(100ms);
    SB_CHECK(!violation.load(std::memory_order_acquire));
    SB_CHECK_EQ(barrier.visible(), 0U);
    SB_CHECK(snapshots_checked.load() > 0);

    release_slow.store(true, std::memory_order_release);
    SB_CHECK(barrier.wait_for_visible(fast_third, 2s));
    stop_reader.store(true, std::memory_order_release);
    reader.join();
    slow_writer.join();

    SB_CHECK(!violation.load(std::memory_order_acquire));
    SB_CHECK_EQ(barrier.visible(), fast_third);
    const auto final_state = table.materialize(barrier.visible());
    SB_CHECK_EQ(final_state.at("key-1"), std::string("value-1"));
    SB_CHECK_EQ(final_state.at("key-2"), std::string("value-2"));
    SB_CHECK_EQ(final_state.at("key-3"), std::string("value-3"));
}

void test_concurrent_counter_snapshot_matches_barrier() {
    constexpr int kWriterThreads = 12;
    constexpr int kOperationsPerThread = 400;
    constexpr Sequence kTotal =
        static_cast<Sequence>(kWriterThreads) * kOperationsPerThread;

    SequenceWalEngine engine(std::make_unique<MemoryWalSink>());
    std::atomic<bool> stop_readers{false};
    std::atomic<bool> violation{false};

    std::vector<std::thread> readers;
    readers.reserve(4);
    for (int reader_index = 0; reader_index < 4; ++reader_index) {
        readers.emplace_back([&] {
            while (!stop_readers.load(std::memory_order_relaxed)) {
                const SequenceSnapshot snapshot = engine.read_snapshot();
                const auto counter = snapshot.values.find("counter");

                if (snapshot.sequence == 0) {
                    if (counter != snapshot.values.end()) {
                        violation.store(true, std::memory_order_release);
                    }
                } else if (counter == snapshot.values.end() ||
                           counter->second != std::to_string(snapshot.sequence)) {
                    violation.store(true, std::memory_order_release);
                }

                std::this_thread::sleep_for(1ms);
            }
        });
    }

    std::vector<std::thread> writers;
    writers.reserve(kWriterThreads);
    for (int writer_index = 0; writer_index < kWriterThreads; ++writer_index) {
        writers.emplace_back([&] {
            for (int operation = 0; operation < kOperationsPerThread; ++operation) {
                engine.submit_put_sequence(
                    "counter",
                    [](Sequence sequence) { return std::to_string(sequence); });
            }
        });
    }

    for (std::thread& writer : writers) {
        writer.join();
    }
    stop_readers.store(true, std::memory_order_release);
    for (std::thread& reader : readers) {
        reader.join();
    }

    SB_CHECK(!violation.load(std::memory_order_acquire));
    const SequenceSnapshot final_snapshot = engine.read_snapshot();
    SB_CHECK_EQ(final_snapshot.sequence, kTotal);
    SB_CHECK_EQ(final_snapshot.values.at("counter"), std::string(std::to_string(kTotal)));
}

void test_concurrent_file_recovery_matches_live_state() {
    const std::filesystem::path directory = sb_test::unique_test_dir("sb_engine_recover");
    const std::filesystem::path path = directory / "engine.wal";

    constexpr int kWriterThreads = 8;
    constexpr int kOperationsPerThread = 40;
    constexpr Sequence kTotal =
        static_cast<Sequence>(kWriterThreads) * kOperationsPerThread;

    std::unordered_map<std::string, std::string> live_state;
    {
        SequenceWalEngineConfig config;
        config.sync_wal = true;
        auto engine = SequenceWalEngine::open_file(path, config);

        std::vector<std::thread> writers;
        writers.reserve(kWriterThreads);
        for (int writer_index = 0; writer_index < kWriterThreads; ++writer_index) {
            writers.emplace_back([&, writer_index] {
                for (int operation = 0; operation < kOperationsPerThread; ++operation) {
                    const int identifier = writer_index * kOperationsPerThread + operation;
                    engine->submit_put("key-" + std::to_string(identifier),
                                       "value-" + std::to_string(identifier));
                }
            });
        }

        for (std::thread& writer : writers) {
            writer.join();
        }

        const SequenceSnapshot snapshot = engine->read_snapshot();
        SB_CHECK_EQ(snapshot.sequence, kTotal);
        SB_CHECK_EQ(snapshot.values.size(), kTotal);
        live_state = snapshot.values;
    }

    SequenceWalEngineConfig recovery_config;
    recovery_config.recovery_policy = ReplayPolicy::SortedAvailable;
    RecoveryOutcome recovered =
        SequenceWalEngine::recover_from_file(path, recovery_config);

    SB_CHECK_EQ(recovered.report.stop_error, FrameDecodeError::Ok);
    SB_CHECK_EQ(recovered.report.stats.applied, kTotal);
    SB_CHECK_EQ(recovered.engine->barrier().visible(), kTotal);
    SB_CHECK(recovered.engine->read_snapshot().values == live_state);

    {
        std::ofstream tail(path, std::ios::binary | std::ios::out | std::ios::app);
        const std::string garbage(64, 'X');
        tail.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    }

    RecoveryOutcome torn_tail =
        SequenceWalEngine::recover_from_file(path, recovery_config);
    SB_CHECK_EQ(torn_tail.report.stop_error, FrameDecodeError::BadMagic);
    SB_CHECK_EQ(torn_tail.report.stats.applied, kTotal);
    SB_CHECK(torn_tail.engine->read_snapshot().values == live_state);

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

void test_truncated_last_frame_recovers_contiguous_prefix() {
    const std::filesystem::path directory = sb_test::unique_test_dir("sb_engine_truncate");
    const std::filesystem::path path = directory / "prefix.wal";
    constexpr int kCount = 100;

    {
        SequenceWalEngineConfig config;
        config.sync_wal = true;
        auto engine = SequenceWalEngine::open_file(path, config);
        for (int sequence = 1; sequence <= kCount; ++sequence) {
            engine->submit_put("key-" + std::to_string(sequence),
                               "value-" + std::to_string(sequence));
        }
    }

    const std::vector<std::uint8_t> bytes = read_wal_file(path);
    std::size_t offset = 0;
    std::size_t last_offset = 0;
    std::size_t last_consumed = 0;
    while (offset < bytes.size()) {
        WalRecord record;
        std::size_t consumed = 0;
        const FrameDecodeResult result =
            decode_wal_frame(std::span<const std::uint8_t>(bytes).subspan(offset),
                             record, consumed);
        SB_CHECK_EQ(result.error, FrameDecodeError::Ok);
        last_offset = offset;
        last_consumed = consumed;
        offset += consumed;
    }

    std::filesystem::resize_file(path, last_offset + last_consumed - 12);

    SequenceWalEngineConfig recovery_config;
    recovery_config.recovery_policy = ReplayPolicy::ContiguousPrefix;
    RecoveryOutcome recovered =
        SequenceWalEngine::recover_from_file(path, recovery_config);

    SB_CHECK_EQ(recovered.report.stop_error, FrameDecodeError::NeedMorePayload);
    SB_CHECK_EQ(recovered.report.stats.applied, static_cast<std::uint64_t>(kCount - 1));
    const SequenceSnapshot snapshot = recovered.engine->read_snapshot();
    SB_CHECK_EQ(snapshot.values.size(), static_cast<std::size_t>(kCount - 1));
    SB_CHECK(snapshot.values.find("key-100") == snapshot.values.end());
    SB_CHECK_EQ(snapshot.values.at("key-99"), std::string("value-99"));

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

void test_delete_record_replays_as_tombstone() {
    const std::filesystem::path directory = sb_test::unique_test_dir("sb_engine_delete");
    const std::filesystem::path path = directory / "delete.wal";

    {
        auto engine = SequenceWalEngine::open_file(path);
        engine->submit_put("visible", "one");
        engine->submit_delete("visible");
        engine->submit_put("other", "two");
    }

    WalState state;
    const ReplayReport report = replay_wal_file(
        path, [&](const WalRecord& record) { state.apply(record); });
    SB_CHECK_EQ(report.stop_error, FrameDecodeError::Ok);
    SB_CHECK_EQ(report.stats.applied, 3U);
    SB_CHECK(!state.contains("visible"));
    SB_CHECK_EQ(state.at("other"), std::string("two"));

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

int main() {
    test_reader_never_observes_sequence_hole();
    test_concurrent_counter_snapshot_matches_barrier();
    test_concurrent_file_recovery_matches_live_state();
    test_truncated_last_frame_recovers_contiguous_prefix();
    test_delete_record_replays_as_tombstone();
    return 0;
}
