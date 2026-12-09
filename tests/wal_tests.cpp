#include "gsb/wal_batch_kernel.hpp"

#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <unistd.h>

using namespace gsb::wal;

namespace {

int g_failures = 0;

#define CHECK(condition)                                                                  \
    do {                                                                                   \
        if (!(condition)) {                                                              \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__                         \
                      << " CHECK(" #condition ")\n";                                       \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (false)

#define CHECK_EQ(actual, expected)                                                          \
    do {                                                                                   \
        auto check_actual = (actual);                                                      \
        auto check_expected = (expected);                                                  \
        if (!(check_actual == check_expected)) {                                           \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__                         \
                      << " CHECK_EQ(" #actual ", " #expected ") actual="                    \
                      << check_actual << " expected=" << check_expected << '\n';             \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (false)

std::filesystem::path make_temp_directory(const std::string& prefix) {
    const char* base = std::getenv("GSB_WAL_TMPDIR");
    if (base == nullptr || *base == '\0') {
        base = std::getenv("TMPDIR");
    }
    std::filesystem::path root =
        (base != nullptr && *base != '\0') ? std::filesystem::path(base)
                                           : std::filesystem::current_path() / "tmp";
    std::error_code error;
    std::filesystem::create_directories(root, error);
    if (error) {
        throw std::runtime_error("cannot create temporary directory: " + error.message());
    }
    std::string pattern = (root / (prefix + "-XXXXXX")).string();
    std::vector<char> template_buffer(pattern.begin(), pattern.end());
    template_buffer.push_back('\0');
    if (::mkdtemp(template_buffer.data()) == nullptr) {
        throw std::runtime_error("cannot create unique test directory: " +
                                 std::string(std::strerror(errno)));
    }
    return std::filesystem::path(template_buffer.data());
}

std::span<const std::byte> byte_span(const std::string& value) {
    return std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(value.data()), value.size());
}

std::string record_string(const RecoveredRecord& record) {
    return std::string(reinterpret_cast<const char*>(record.payload.data()),
                       record.payload.size());
}

std::filesystem::path first_segment(const std::filesystem::path& directory) {
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("wal-", 0) == 0 && name.size() > 8) {
            return entry.path();
        }
    }
    throw std::runtime_error("no WAL segment found");
}

void test_dynamic_wait_policy() {
    WalConfig config;
    config.max_merge_wait = std::chrono::microseconds(200);
    config.target_batch_records = 8;
    config.burst_submitters = 4;
    DynamicWaitPolicy policy(config);

    LoadSnapshot light;
    light.active_submitters = 1;
    light.batch_records = 1;
    light.batch_bytes = 16;
    WaitDecision light_decision = policy.decide(light);
    CHECK(light_decision.flush_now);
    CHECK_EQ(light_decision.wait.count(), 0);

    LoadSnapshot all_captured;
    all_captured.active_submitters = 4;
    all_captured.batch_records = 4;
    all_captured.batch_bytes = 64;
    WaitDecision captured = policy.decide(all_captured);
    CHECK(captured.flush_now);

    LoadSnapshot missing_straggler;
    missing_straggler.active_submitters = 5;
    missing_straggler.batch_records = 4;
    missing_straggler.batch_bytes = 64;
    WaitDecision burst = policy.decide(missing_straggler);
    CHECK(!burst.flush_now);
    CHECK(burst.wait > Duration::zero());
    CHECK(burst.wait <= config.max_merge_wait);
    CHECK(policy.latest_wait_ns() > 0);

    LoadSnapshot full;
    full.active_submitters = 16;
    full.batch_records = 8;
    full.batch_bytes = 512;
    CHECK(policy.decide(full).flush_now);

    policy.record_batch(8, 4096, std::chrono::microseconds(10));
    CHECK(policy.smoothed_fill() > 0.7);
    WaitDecision after_fill = policy.decide(missing_straggler);
    CHECK(after_fill.wait <= config.max_merge_wait);
}

void test_cross_segment_anchors() {
    const auto directory = make_temp_directory("cross-segment");
    WalConfig config;
    config.directory = directory;
    config.segment_max_bytes = 128;

    SegmentWal wal(config);
    wal.open();
    CHECK_EQ(wal.begin_batch(), 1ULL);
    wal.rotate_segment();
    const std::uint64_t alpha_sequence = wal.append_record(byte_span("alpha"));
    wal.rotate_segment();
    const std::uint64_t beta_sequence = wal.append_record(byte_span("beta"));
    const WrittenBatchInfo info = wal.commit_batch();
    CHECK(info.crosses_segment);
    CHECK_EQ(info.begin_segment, 1ULL);
    CHECK_EQ(info.end_segment, 3ULL);
    CHECK_EQ(info.record_count, 2U);
    wal.close();

    const RecoveryReport report = SegmentWal::recover(directory);
    CHECK_EQ(report.segments_scanned, 3ULL);
    CHECK_EQ(report.complete_batches, 1ULL);
    CHECK_EQ(report.cross_segment_batches, 1ULL);
    CHECK_EQ(report.discarded_batches(), 0ULL);

    const auto batches = SegmentWal::recover_all(directory);
    CHECK_EQ(batches.size(), 1U);
    if (batches.size() == 1) {
        const RecoveredBatch& batch = batches.front();
        CHECK_EQ(batch.batch_id, 1ULL);
        CHECK(batch.crosses_segment);
        CHECK_EQ(batch.begin_segment, 1ULL);
        CHECK_EQ(batch.end_segment, 3ULL);
        CHECK_EQ(batch.records.size(), 2U);
        if (batch.records.size() == 2) {
            CHECK_EQ(batch.records[0].sequence, alpha_sequence);
            CHECK_EQ(batch.records[1].sequence, beta_sequence);
            CHECK_EQ(record_string(batch.records[0]), std::string("alpha"));
            CHECK_EQ(record_string(batch.records[1]), std::string("beta"));
        }
    }
}

void test_half_batch_discard_and_restart() {
    const auto directory = make_temp_directory("half-batch");
    WalConfig config;
    config.directory = directory;
    config.segment_max_bytes = 128;

    {
        SegmentWal wal(config);
        wal.open();
        wal.begin_batch();
        wal.append_record(byte_span("good-record"));
        wal.commit_batch();

        wal.begin_batch();
        wal.append_record(byte_span("half-one"));
        wal.rotate_segment();
        wal.append_record(byte_span("half-two"));
        // Simulate a crash before END: no commit_batch(), no explicit close.
    }

    std::vector<std::uint64_t> replayed_batch_ids;
    const RecoveryReport report = SegmentWal::recover(
        directory, [&](const RecoveredBatch& batch) {
            replayed_batch_ids.push_back(batch.batch_id);
        });
    CHECK_EQ(report.complete_batches, 1ULL);
    CHECK_EQ(report.discarded_orphan_batches, 1ULL);
    CHECK_EQ(report.discarded_batches(), 1ULL);
    CHECK_EQ(replayed_batch_ids.size(), 1U);
    if (!replayed_batch_ids.empty()) {
        CHECK_EQ(replayed_batch_ids.front(), 1ULL);
    }

    const auto first_recovery = SegmentWal::recover_all(directory);
    CHECK_EQ(first_recovery.size(), 1U);
    if (!first_recovery.empty()) {
        CHECK_EQ(first_recovery.front().records.size(), 1U);
        CHECK_EQ(record_string(first_recovery.front().records.front()),
                 std::string("good-record"));
    }

    WalConfig kernel_config = config;
    kernel_config.max_batch_records = 16;
    kernel_config.max_merge_wait = std::chrono::microseconds(10);
    WalBatchKernel kernel(kernel_config);
    kernel.start();
    constexpr int restart_records = 24;
    for (int i = 0; i < restart_records; ++i) {
        kernel.submit("restart-record-" + std::to_string(i));
    }
    kernel.stop();

    const auto final_batches = SegmentWal::recover_all(directory);
    std::unordered_set<std::string> recovered_payloads;
    std::size_t recovered_records = 0;
    for (const RecoveredBatch& batch : final_batches) {
        for (const RecoveredRecord& record : batch.records) {
            ++recovered_records;
            recovered_payloads.insert(record_string(record));
        }
    }
    CHECK_EQ(recovered_records, static_cast<std::size_t>(restart_records + 1));
    CHECK(recovered_payloads.count("good-record") == 1);
    CHECK(recovered_payloads.count("half-one") == 0);
    CHECK(recovered_payloads.count("half-two") == 0);
    for (int i = 0; i < restart_records; ++i) {
        CHECK(recovered_payloads.count("restart-record-" + std::to_string(i)) == 1);
    }

    const KernelStats stats = kernel.stats();
    CHECK_EQ(stats.records_committed, static_cast<std::uint64_t>(restart_records));
    CHECK(stats.batches_committed >= 1);
    CHECK(!stats.fatal);
}

void test_checksum_failure_and_torn_tail() {
    const auto corrupt_directory = make_temp_directory("corrupt-frame");
    WalConfig corrupt_config;
    corrupt_config.directory = corrupt_directory;
    {
        SegmentWal wal(corrupt_config);
        wal.open();
        wal.begin_batch();
        wal.append_record(byte_span("corrupt-payload"));
        wal.commit_batch();
    }

    const std::filesystem::path corrupt_segment = first_segment(corrupt_directory);
    {
        std::fstream file(corrupt_segment,
                          std::ios::in | std::ios::out | std::ios::binary);
        CHECK(file.is_open());
        file.seekg(-1, std::ios::end);
        char original = 0;
        file.read(&original, 1);
        file.seekp(-1, std::ios::end);
        char flipped = static_cast<char>(original ^ 0xFF);
        file.write(&flipped, 1);
        file.flush();
    }
    const RecoveryReport corrupt_report = SegmentWal::recover(corrupt_directory);
    CHECK_EQ(corrupt_report.complete_batches, 0ULL);
    CHECK(corrupt_report.checksum_failures >= 1ULL);
    CHECK_EQ(corrupt_report.discarded_batches(), 1ULL);

    const auto torn_directory = make_temp_directory("torn-tail");
    WalConfig torn_config;
    torn_config.directory = torn_directory;
    {
        SegmentWal wal(torn_config);
        wal.open();
        wal.begin_batch();
        wal.append_record(byte_span("still-complete"));
        wal.commit_batch();
    }
    const std::filesystem::path torn_segment = first_segment(torn_directory);
    {
        std::ofstream output(torn_segment,
                             std::ios::binary | std::ios::app);
        CHECK(output.is_open());
        const char junk[9] = {
            static_cast<char>(0x47), static_cast<char>(0x53),
            static_cast<char>(0x42), static_cast<char>(0x31),
            static_cast<char>(0x01), static_cast<char>(0x00),
            static_cast<char>(0x01), static_cast<char>(0x00),
            static_cast<char>(0xAA)};
        output.write(junk, sizeof(junk));
    }
    const RecoveryReport torn_report = SegmentWal::recover(torn_directory);
    CHECK_EQ(torn_report.complete_batches, 1ULL);
    CHECK_EQ(torn_report.torn_frames, 1ULL);
    CHECK_EQ(torn_report.truncated_segments, 1ULL);
}

void test_concurrent_kernel_exact_recovery() {
    const auto directory = make_temp_directory("concurrent-kernel");
    WalConfig config;
    config.directory = directory;
    config.segment_max_bytes = 64ULL * 1024;
    config.target_batch_records = 16;
    config.max_batch_records = 64;
    config.max_batch_bytes = 64ULL * 1024;
    config.max_merge_wait = std::chrono::microseconds(20);

    WalBatchKernel kernel(config);
    kernel.start();

    constexpr int thread_count = 8;
    constexpr int records_per_thread = 250;
    constexpr int total_records = thread_count * records_per_thread;
    std::atomic<int> next_id{0};
    std::vector<std::exception_ptr> errors(thread_count);
    std::vector<std::thread> workers;
    workers.reserve(thread_count);

    for (int thread = 0; thread < thread_count; ++thread) {
        workers.emplace_back([&, thread] {
            try {
                for (int i = 0; i < records_per_thread; ++i) {
                    const int id = next_id.fetch_add(1);
                    const std::string payload =
                        "rec-" + std::to_string(id) + "-" +
                        std::string(48, static_cast<char>('a' + thread % 26));
                    const CommitOutcome outcome = kernel.submit(payload);
                    if (outcome.record_sequence == 0 || outcome.batch_id == 0) {
                        throw std::runtime_error("invalid commit outcome");
                    }
                }
            } catch (...) {
                errors[thread] = std::current_exception();
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }
    for (const std::exception_ptr& error : errors) {
        CHECK(error == nullptr);
    }

    kernel.stop();

    const auto batches = SegmentWal::recover_all(directory);
    std::unordered_set<std::string> recovered;
    std::size_t recovered_records = 0;
    std::uint64_t cross_batches = 0;
    for (const RecoveredBatch& batch : batches) {
        if (batch.crosses_segment) {
            ++cross_batches;
        }
        for (const RecoveredRecord& record : batch.records) {
            ++recovered_records;
            recovered.insert(record_string(record));
        }
    }

    CHECK_EQ(recovered_records, static_cast<std::size_t>(total_records));
    CHECK_EQ(recovered.size(), static_cast<std::size_t>(total_records));
    for (int id = 0; id < total_records; ++id) {
        bool found = false;
        for (char filler = 'a'; filler <= 'z' && !found; ++filler) {
            const std::string expected =
                "rec-" + std::to_string(id) + "-" + std::string(48, filler);
            if (recovered.count(expected) == 1) {
                found = true;
            }
        }
        CHECK(found);
    }

    const KernelStats stats = kernel.stats();
    CHECK_EQ(stats.submissions, static_cast<std::uint64_t>(total_records));
    CHECK_EQ(stats.records_committed, static_cast<std::uint64_t>(total_records));
    CHECK(stats.batches_committed > 0);
    CHECK(stats.max_batch_records > 1);
    CHECK(!stats.fatal);
    std::cout << "concurrent recovery: records=" << recovered_records
              << " batches=" << batches.size()
              << " cross_segment_batches=" << cross_batches
              << " max_batch=" << stats.max_batch_records
              << " avg_merge_ns=" << stats.average_merge_wait_ns << '\n';
}

}  // namespace

int main() {
    test_dynamic_wait_policy();
    test_cross_segment_anchors();
    test_half_batch_discard_and_restart();
    test_checksum_failure_and_torn_tail();
    test_concurrent_kernel_exact_recovery();

    if (g_failures != 0) {
        std::cerr << "\nWAL tests failed with " << g_failures << " check failures\n";
        return 1;
    }
    std::cout << "\nAll WAL kernel tests passed\n";
    return 0;
}
