#include "ringlog/ringlog.hpp"
#include "ringlog/crc32c.hpp"
#include "ringlog/memory_storage.hpp"
#include "ringlog/posix_storage.hpp"

#include "fault_support.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace ringlog;

namespace {

int g_failures = 0;

#define CHECK(condition)                                                                          \
    do {                                                                                           \
        if (!(condition)) {                                                                       \
            std::cerr << "CHECK failed: " << #condition << " at " << __FILE__ << ':'              \
                      << __LINE__ << '\n';                                                        \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

struct DiskSet {
    std::vector<std::shared_ptr<std::vector<std::uint8_t>>> bytes;

    DiskSet(std::uint32_t count, std::uint64_t capacity)
        : bytes() {
        bytes.reserve(count);
        for (std::uint32_t id = 0; id < count; ++id) {
            bytes.push_back(std::make_shared<std::vector<std::uint8_t>>(
                static_cast<std::size_t>(capacity), 0));
        }
    }

    StorageFactory factory() {
        return [this](std::uint32_t id, std::uint64_t)
                   -> std::unique_ptr<IStorage> {
            return std::make_unique<MemoryStorage>(bytes.at(id));
        };
    }
};

Config test_config(std::uint32_t count = 2, std::uint64_t capacity = 8192) {
    Config config;
    config.segment_count = count;
    config.segment_capacity = capacity;
    config.max_payload = 512;
    config.fsync_each_append = true;
    config.reclaim_mode = Config::ReclaimMode::None;
    config.start_reclaimer = false;
    return config;
}

void test_crc_known_vector() {
    const char input[] = "123456789";
    CHECK(crc32c::checksum(input, sizeof(input) - 1) == 0xE3069283u);
}

void test_frame_roundtrip_and_tears() {
    std::vector<std::uint8_t> payload(300);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>((i * 37u + 11u) & 0xFFu);
    }

    const std::uint32_t total = frame_total_size(static_cast<std::uint32_t>(payload.size()));
    CHECK(total == 512);
    std::vector<std::uint8_t> frame(total, 0xAA);

    EncodeFrameOptions options;
    options.epoch = 0x1234;
    options.sequence = 0x5678;
    options.segment_id = 7;
    options.segment_epoch = 0x1234;
    options.payload = payload;
    encode_frame(frame, options);

    FrameHeaderFields header;
    CHECK(validate_frame_bytes(frame.data(), frame.size(), header));
    CHECK(header.epoch == 0x1234);
    CHECK(header.sequence == 0x5678);
    CHECK(header.segment_id == 7);
    CHECK(header.payload_length == payload.size());
    CHECK(std::memcmp(frame.data() + kFrameHeaderSize, payload.data(), payload.size()) == 0);

    std::vector<std::uint8_t> corrupted_header = frame;
    corrupted_header[100] ^= 0x01;
    FrameHeaderFields decoded;
    CHECK(!validate_frame_bytes(corrupted_header.data(), corrupted_header.size(), decoded));

    std::vector<std::uint8_t> corrupted_payload = frame;
    corrupted_payload[kFrameHeaderSize + 12] ^= 0x80;
    CHECK(!validate_frame_bytes(corrupted_payload.data(), corrupted_payload.size(), decoded));

    std::vector<std::uint8_t> half_sector_tear = frame;
    std::fill(half_sector_tear.begin() + kSectorSize / 2, half_sector_tear.end(),
              std::uint8_t{0});
    CHECK(!validate_frame_bytes(half_sector_tear.data(), half_sector_tear.size(), decoded));

    HeaderDecodeError error = decode_frame_header(half_sector_tear.data(),
                                                   half_sector_tear.size(), decoded);
    CHECK(error == HeaderDecodeError::Ok);
    CHECK(decoded.payload_length == payload.size());
}

void test_stale_epoch_sectors_are_filtered() {
    DiskSet disks(2, 8192);
    Config config = test_config();
    {
        RingLog log(config, disks.factory());
        for (int i = 0; i < 5; ++i) {
            std::vector<std::uint8_t> payload(64 + static_cast<std::size_t>(i));
            std::fill(payload.begin(), payload.end(), static_cast<std::uint8_t>(0x40 + i));
            AppendResult result = log.append(payload);
            CHECK(result.sequence == static_cast<std::uint64_t>(i + 1));
            CHECK(result.segment_id == 0);
            CHECK(result.epoch == 1);
        }
    }

    RecoveryResult before = RingLog::scan(config, disks.factory());
    CHECK(before.records.size() == 5);
    CHECK(before.segments[0].descriptor_valid);
    CHECK(before.segments[0].descriptor.epoch == 1);

    // Reuse segment zero with a new monotonic epoch. Old valid epoch-1 frames remain
    // physically present after the new epoch-2 frame at the data start.
    MemoryStorage disk(disks.bytes[0]);
    SegmentDescriptor new_descriptor;
    new_descriptor.descriptor_sequence = 2;
    new_descriptor.epoch = 2;
    new_descriptor.segment_id = 0;
    new_descriptor.sector_size = kSectorSize;
    new_descriptor.capacity = 8192;
    new_descriptor.data_start = kDataStartOffset;
    new_descriptor.data_end = 8192 - kTailGuardSize;
    new_descriptor.last_sequence = 100;
    std::array<std::uint8_t, kSectorSize> descriptor_sector{};
    encode_segment_descriptor(descriptor_sector, new_descriptor);
    disk.write_at(0, descriptor_sector.data(), descriptor_sector.size());
    disk.write_at(kSectorSize, descriptor_sector.data(), descriptor_sector.size());

    const std::vector<std::uint8_t> new_payload = {'n', 'e', 'w', '-', 'e', 'r', 'a'};
    std::vector<std::uint8_t> new_frame(frame_total_size(
        static_cast<std::uint32_t>(new_payload.size())));
    EncodeFrameOptions new_options;
    new_options.epoch = 2;
    new_options.sequence = 100;
    new_options.segment_id = 0;
    new_options.segment_epoch = 2;
    new_options.payload = new_payload;
    encode_frame(new_frame, new_options);
    disk.write_at(kDataStartOffset, new_frame.data(), new_frame.size());

    std::vector<std::uint8_t> guard(kSectorSize);
    EncodeFrameOptions guard_options;
    guard_options.frame_type = FrameType::BoundaryGuard;
    guard_options.flags = kFrameFlagActiveBoundary;
    guard_options.epoch = 2;
    guard_options.sequence = 2;
    guard_options.segment_id = 0;
    guard_options.segment_epoch = 2;
    encode_frame(guard, guard_options);
    disk.write_at(8192 - kTailGuardSize, guard.data(), guard.size());

    // Tear the first descriptor copy at its half-sector boundary; the second copy must win.
    std::vector<std::uint8_t> torn_slot(kSectorSize);
    disk.read_at(0, torn_slot.data(), torn_slot.size());
    torn_slot[300] ^= 0xFFu;
    disk.write_at(0, torn_slot.data(), torn_slot.size());

    RecoveryResult after = RingLog::scan(config, disks.factory());
    CHECK(after.segments[0].descriptor_valid);
    CHECK(after.segments[0].descriptor.epoch == 2);
    CHECK(after.records.size() == 1);
    if (after.records.size() == 1) {
        CHECK(after.records[0].sequence == 100);
        CHECK(after.records[0].epoch == 2);
        CHECK(after.records[0].payload == new_payload);
    }

    // Corrupt the first committed frame's second half while a later frame is durable.
    DiskSet tear_disks(2, 8192);
    {
        RingLog log(config, tear_disks.factory());
        for (int i = 0; i < 2; ++i) {
            std::vector<std::uint8_t> payload(200, static_cast<std::uint8_t>(i + 1));
            log.append(payload);
        }
    }
    auto& bytes = tear_disks.bytes[0];
    std::fill(bytes->begin() + kDataStartOffset + kSectorSize / 2,
              bytes->begin() + kDataStartOffset + kSectorSize, 0);

    RecoveryResult resync = RingLog::scan(config, tear_disks.factory());
    CHECK(resync.records.size() == 1);
    if (resync.records.size() == 1) {
        CHECK(resync.records[0].sequence == 2);
        CHECK(resync.records[0].payload[0] == 2);
    }
}

bool concurrent_reclaim_test() {
    const char* test_dir_env = std::getenv("RINGLOG_TEST_DIR");
    const char* tmpdir_env = std::getenv("TMPDIR");
    std::filesystem::path directory;
    if (test_dir_env != nullptr && *test_dir_env != '\0') {
        directory = test_dir_env;
    } else if (tmpdir_env != nullptr && *tmpdir_env != '\0') {
        directory = std::filesystem::path(tmpdir_env) / "ringlog-tsan";
    } else {
        directory = "/tmp/ringlog-tsan";
    }
    directory /= "concurrent-reclaim";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);

    Config config;
    config.directory = directory;
    config.segment_count = 8;
    config.segment_capacity = 32 * 1024;
    config.max_payload = 256;
    config.reclaim_mode = Config::ReclaimMode::Ring;
    config.start_reclaimer = true;
    config.reclaim_interval = std::chrono::milliseconds{2};

    struct LedgerItem {
        std::vector<std::uint8_t> payload;
        std::uint32_t segment_id;
        std::uint64_t epoch;
    };
    std::mutex ledger_mutex;
    std::map<std::uint64_t, LedgerItem> ledger;
    std::atomic<bool> worker_failed{false};

    {
        RingLog log(config);
        constexpr int worker_count = 6;
        constexpr int per_worker = 160;
        std::vector<std::thread> workers;
        workers.reserve(worker_count);
        for (int worker = 0; worker < worker_count; ++worker) {
            workers.emplace_back([&, worker] {
                std::mt19937_64 rng(0x9E3779B97F4A7C15ULL ^
                                    static_cast<std::uint64_t>(worker) * 0xBF58476D1CE4E5B9ULL);
                for (int iteration = 0; iteration < per_worker; ++iteration) {
                    std::vector<std::uint8_t> payload =
                        sim::make_random_payload(0x1234, worker, iteration, rng, 128);
                    try {
                        AppendResult result = log.append(payload);
                        std::lock_guard lock(ledger_mutex);
                        ledger.emplace(result.sequence,
                                       LedgerItem{std::move(payload), result.segment_id,
                                                  result.epoch});
                    } catch (const std::exception& error) {
                        std::cerr << "concurrent append failed: " << error.what() << '\n';
                        worker_failed.store(true);
                    }
                }
            });
        }
        for (std::thread& worker : workers) {
            worker.join();
        }
        log.stop_reclaimer();

        RecoveryResult snapshot = log.recovery_snapshot();
        std::map<std::uint32_t, std::uint64_t> current_epoch;
        for (const RecoveredSegment& segment : snapshot.segments) {
            if (segment.descriptor_valid) {
                current_epoch[segment.segment_id] = segment.descriptor.epoch;
            }
        }

        std::set<std::uint64_t> seen_sequences;
        for (const Record& record : snapshot.records) {
            if (!seen_sequences.insert(record.sequence).second) {
                std::cerr << "duplicate recovered sequence " << record.sequence << '\n';
                ++g_failures;
            }
            const auto epoch_it = current_epoch.find(record.segment_id);
            if (epoch_it == current_epoch.end() || epoch_it->second != record.epoch) {
                std::cerr << "stale epoch record resurrected: seq=" << record.sequence
                          << " epoch=" << record.epoch << '\n';
                ++g_failures;
            }
            const auto ledger_it = ledger.find(record.sequence);
            if (ledger_it != ledger.end() &&
                current_epoch[record.segment_id] == ledger_it->second.epoch &&
                ledger_it->second.payload != record.payload) {
                std::cerr << "payload mismatch for retained sequence " << record.sequence
                          << '\n';
                ++g_failures;
            }
        }

        for (const auto& [sequence, item] : ledger) {
            const auto epoch_it = current_epoch.find(item.segment_id);
            if (epoch_it == current_epoch.end() || epoch_it->second != item.epoch) {
                continue;
            }
            const auto recovered = std::find_if(
                snapshot.records.begin(), snapshot.records.end(),
                [sequence](const Record& record) { return record.sequence == sequence; });
            if (recovered == snapshot.records.end()) {
                std::cerr << "committed current-generation record lost: " << sequence << '\n';
                ++g_failures;
            } else if (recovered->payload != item.payload) {
                std::cerr << "committed payload changed: " << sequence << '\n';
                ++g_failures;
            }
        }
    }

    RecoveryResult restarted = RingLog::scan(config, make_posix_storage_factory(directory));
    std::set<std::uint64_t> restart_sequences;
    for (const Record& record : restarted.records) {
        if (!restart_sequences.insert(record.sequence).second) {
            std::cerr << "duplicate restart sequence " << record.sequence << '\n';
            ++g_failures;
        }
    }

    std::cout << "concurrent reclaim test: ledger=" << ledger.size()
              << " recovered=" << restarted.records.size() << '\n';
    return !worker_failed.load() && g_failures == 0;
}

} // namespace

int main(int argc, char** argv) {
    test_crc_known_vector();
    test_frame_roundtrip_and_tears();
    test_stale_epoch_sectors_are_filtered();

    bool run_concurrency = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--concurrency" || std::string(argv[i]) == "--all") {
            run_concurrency = true;
        }
    }
    if (run_concurrency) {
        concurrent_reclaim_test();
    }

    if (g_failures == 0) {
        std::cout << "ringlog unit tests passed\n";
        return 0;
    }
    std::cerr << "ringlog unit tests failed with " << g_failures << " checks\n";
    return 1;
}
