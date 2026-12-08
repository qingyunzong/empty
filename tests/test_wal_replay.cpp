#include "sb/wal_replay.hpp"

#include "sb_test_util.hpp"
#include "test_temp_path.hpp"

#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace sb;

void append_encoded_record(std::vector<std::uint8_t>& log, const WalRecord& record) {
    const std::vector<std::uint8_t> frame = encode_wal_frame(record);
    log.insert(log.end(), frame.begin(), frame.end());
}

void test_out_of_order_frames_replayed_by_sequence() {
    std::vector<std::uint8_t> log;
    append_encoded_record(log, make_put_record(2, "key", "v2"));
    append_encoded_record(log, make_put_record(3, "key", "v3"));
    append_encoded_record(log, make_put_record(1, "key", "v1"));

    WalState state;
    const ReplayReport report = replay_wal_bytes(
        std::span<const std::uint8_t>(log),
        [&](const WalRecord& record) { state.apply(record); },
        ReplayPolicy::ContiguousPrefix);

    SB_CHECK_EQ(report.stop_error, FrameDecodeError::Ok);
    SB_CHECK_EQ(report.frames_decoded, 3U);
    SB_CHECK_EQ(report.stats.applied, 3U);
    SB_CHECK_EQ(report.stats.last_applied_sequence, 3U);
    SB_CHECK_EQ(state.at("key"), std::string("v3"));
}

void test_torn_tail_stops_at_complete_prefix() {
    std::vector<std::uint8_t> log;
    append_encoded_record(log, make_put_record(1, "key-1", "value-one-payload"));
    append_encoded_record(log, make_put_record(2, "key-2", "value-two-payload"));
    append_encoded_record(log, make_put_record(3, "key-3", "value-three-payload"));
    log.resize(log.size() - 10);

    WalState state;
    const ReplayReport report = replay_wal_bytes(
        std::span<const std::uint8_t>(log),
        [&](const WalRecord& record) { state.apply(record); });

    SB_CHECK_EQ(report.stop_error, FrameDecodeError::NeedMorePayload);
    SB_CHECK_EQ(report.frames_decoded, 2U);
    SB_CHECK_EQ(report.stats.applied, 2U);
    SB_CHECK(state.contains("key-1"));
    SB_CHECK(state.contains("key-2"));
    SB_CHECK(!state.contains("key-3"));
    SB_CHECK(report.trailing_bytes > 0U);
}

void test_corrupt_frame_stops_replay() {
    const std::vector<std::uint8_t> first =
        encode_wal_frame(make_put_record(1, "key-1", "value-1"));
    const std::vector<std::uint8_t> second =
        encode_wal_frame(make_put_record(2, "key-2", "value-2"));
    const std::vector<std::uint8_t> third =
        encode_wal_frame(make_put_record(3, "key-3", "value-3"));

    std::vector<std::uint8_t> log;
    log.insert(log.end(), first.begin(), first.end());
    log.insert(log.end(), second.begin(), second.end());
    log.insert(log.end(), third.begin(), third.end());
    log[first.size() + kWalHeaderSize] ^= 0x01U;

    WalState state;
    const ReplayReport report = replay_wal_bytes(
        std::span<const std::uint8_t>(log),
        [&](const WalRecord& record) { state.apply(record); });

    SB_CHECK_EQ(report.stop_error, FrameDecodeError::BadChecksum);
    SB_CHECK_EQ(report.frames_decoded, 1U);
    SB_CHECK_EQ(report.stats.applied, 1U);
    SB_CHECK(state.contains("key-1"));
    SB_CHECK(!state.contains("key-2"));
    SB_CHECK(!state.contains("key-3"));
}

void test_policy_gap_handling() {
    std::vector<std::uint8_t> log;
    append_encoded_record(log, make_put_record(2, "late-key", "late-value"));

    const std::vector<std::uint8_t> first =
        encode_wal_frame(make_put_record(1, "early-key", "early-value"));
    log.insert(log.end(), first.begin(), first.end() - 5);

    WalState strict_state;
    const ReplayReport strict = replay_wal_bytes(
        std::span<const std::uint8_t>(log),
        [&](const WalRecord& record) { strict_state.apply(record); },
        ReplayPolicy::ContiguousPrefix);
    SB_CHECK_EQ(strict.stop_error, FrameDecodeError::NeedMorePayload);
    SB_CHECK_EQ(strict.stats.ingested, 1U);
    SB_CHECK_EQ(strict.stats.applied, 0U);
    SB_CHECK_EQ(strict.stats.buffered, 1U);
    SB_CHECK(!strict_state.contains("late-key"));

    WalState salvage_state;
    const ReplayReport salvage = replay_wal_bytes(
        std::span<const std::uint8_t>(log),
        [&](const WalRecord& record) { salvage_state.apply(record); },
        ReplayPolicy::SortedAvailable);
    SB_CHECK_EQ(salvage.stop_error, FrameDecodeError::NeedMorePayload);
    SB_CHECK_EQ(salvage.stats.applied, 1U);
    SB_CHECK_EQ(salvage_state.at("late-key"), std::string("late-value"));
}

void test_concurrent_file_wal_and_replay() {
    const std::filesystem::path directory = sb_test::unique_test_dir("sb_wal_replay");
    const std::filesystem::path path = directory / "ordered-concurrent.wal";

    constexpr int kThreads = 8;
    constexpr int kOperationsPerThread = 100;
    constexpr Sequence kTotal =
        static_cast<Sequence>(kThreads) * kOperationsPerThread;

    SequenceBarrier allocator;
    {
        OrderedWalLog wal(std::make_unique<FileWalSink>(path));
        std::vector<std::thread> writers;
        writers.reserve(kThreads);

        for (int thread_index = 0; thread_index < kThreads; ++thread_index) {
            writers.emplace_back([&] {
                for (int operation = 0; operation < kOperationsPerThread; ++operation) {
                    const Sequence sequence = allocator.allocate();
                    WalRecord record = make_put_record(
                        sequence,
                        "key-" + std::to_string(sequence),
                        "value-" + std::to_string(sequence));
                    wal.append(record, false);
                }
            });
        }

        for (std::thread& writer : writers) {
            writer.join();
        }
        SB_CHECK_EQ(wal.appended_through(), kTotal);
        SB_CHECK_EQ(wal.pending_count(), 0U);
    }

    const std::vector<std::uint8_t> bytes = read_wal_file(path);
    std::size_t offset = 0;
    Sequence expected_sequence = 1;
    while (offset < bytes.size()) {
        WalRecord record;
        std::size_t consumed = 0;
        const FrameDecodeResult decoded =
            decode_wal_frame(std::span<const std::uint8_t>(bytes).subspan(offset),
                             record, consumed);
        SB_CHECK_EQ(decoded.error, FrameDecodeError::Ok);
        SB_CHECK_EQ(record.sequence, expected_sequence);
        ++expected_sequence;
        offset += consumed;
    }
    SB_CHECK_EQ(expected_sequence, kTotal + 1);

    WalState state;
    const ReplayReport report = replay_wal_file(
        path, [&](const WalRecord& record) { state.apply(record); });
    SB_CHECK_EQ(report.stop_error, FrameDecodeError::Ok);
    SB_CHECK_EQ(report.frames_decoded, kTotal);
    SB_CHECK_EQ(report.stats.applied, kTotal);
    SB_CHECK_EQ(state.size(), kTotal);

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

void test_concurrent_coordinator_ingestion() {
    constexpr int kProducerThreads = 8;
    constexpr int kRecordsPerThread = 200;
    constexpr Sequence kTotal =
        static_cast<Sequence>(kProducerThreads) * kRecordsPerThread;

    WalState state;
    WalReplayCoordinator coordinator(
        [&](const WalRecord& record) { state.apply(record); },
        ReplayPolicy::ContiguousPrefix);

    std::vector<std::thread> producers;
    producers.reserve(kProducerThreads);
    for (int thread_index = 0; thread_index < kProducerThreads; ++thread_index) {
        producers.emplace_back([&, thread_index] {
            const Sequence base =
                static_cast<Sequence>(thread_index) * kRecordsPerThread;
            for (int operation = 0; operation < kRecordsPerThread; ++operation) {
                const Sequence sequence = base + static_cast<Sequence>(operation) + 1;
                const WalRecord record = make_put_record(
                    sequence,
                    "parallel-key-" + std::to_string(sequence),
                    "parallel-value-" + std::to_string(sequence));
                const IngestStatus status = coordinator.ingest(record);
                SB_CHECK(status != IngestStatus::Rejected);
            }
        });
    }

    for (std::thread& producer : producers) {
        producer.join();
    }
    coordinator.finish();

    const ReplayStats stats = coordinator.stats();
    SB_CHECK_EQ(stats.ingested, kTotal);
    SB_CHECK_EQ(stats.applied, kTotal);
    SB_CHECK_EQ(stats.last_applied_sequence, kTotal);
    SB_CHECK_EQ(stats.buffered, 0U);
    SB_CHECK_EQ(state.size(), kTotal);
    SB_CHECK_EQ(state.at("parallel-key-" + std::to_string(kTotal)),
               std::string("parallel-value-") + std::to_string(kTotal));
}

int main() {
    test_out_of_order_frames_replayed_by_sequence();
    test_torn_tail_stops_at_complete_prefix();
    test_corrupt_frame_stops_replay();
    test_policy_gap_handling();
    test_concurrent_file_wal_and_replay();
    test_concurrent_coordinator_ingestion();
    return 0;
}
