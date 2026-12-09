#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

#include "manifest_kernel/error.hpp"
#include "manifest_kernel/crc32.hpp"
#include "manifest_kernel/fs.hpp"
#include "manifest_kernel/manager.hpp"
#include "manifest_kernel/pointer.hpp"
#include "manifest_kernel/recovery.hpp"

#include "test_util.hpp"

using namespace mk;
namespace fs = std::filesystem;

namespace {

int g_checks = 0;

#define MK_CHECK(condition)                                                                  \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(condition)) {                                                                  \
            std::cerr << "CHECK failed: " << #condition << " at " << __FILE__ << ":"         \
                      << __LINE__ << '\n';                                                   \
            throw std::runtime_error("assertion failed: " #condition);                       \
        }                                                                                    \
    } while (0)

ManifestEntry make_entry(std::uint64_t id, std::uint32_t level = 0) {
    ManifestEntry entry;
    entry.file_id = id;
    entry.name = mktest::data_file_name(id);
    entry.size = 1024 + id * 37;
    entry.checksum = 0x9e3779b9U ^ static_cast<std::uint32_t>(id * 2654435761ULL);
    entry.level = level;
    entry.flags = static_cast<std::uint32_t>(id & 3U);
    return entry;
}

void test_crc_and_codec_roundtrip() {
    MK_CHECK(crc32_ieee("123456789", 9) == 0xcbf43926U);

    ManifestState state;
    state.generation = 7;
    state.sequence = 42;
    state.upsert(make_entry(1, 3));
    ManifestEntry unicode_entry = make_entry(2, 4);
    unicode_entry.name = "data/\xe6\x96\x87\xe4\xbb\xb6-2.sst";
    state.upsert(unicode_entry);

    const Bytes encoded = ManifestCodec::encode_compact(state);
    const ManifestCodec::DecodeResult decoded = ManifestCodec::decode(encoded);
    MK_CHECK(decoded.complete);
    MK_CHECK(decoded.frame_count == 1);
    MK_CHECK(decoded.state.generation == 7);
    MK_CHECK(decoded.state.sequence == 42);
    MK_CHECK(decoded.state.size() == 2);

    const ManifestEntry* first = decoded.state.find(1);
    const ManifestEntry* second = decoded.state.find(2);
    MK_CHECK(first != nullptr && *first == make_entry(1, 3));
    MK_CHECK(second != nullptr && second->name == unicode_entry.name);
    MK_CHECK(second->level == 4);

    Bytes corrupted = encoded;
    corrupted[corrupted.size() - 1] ^= 0xffU;
    bool threw_checksum = false;
    try {
        ManifestCodec::decode(corrupted);
    } catch (const ManifestError& error) {
        threw_checksum = error.code() == ErrorCode::ChecksumMismatch ||
                         error.code() == ErrorCode::CorruptManifest;
    }
    MK_CHECK(threw_checksum);

    Bytes truncated = encoded;
    truncated.resize(encoded.size() - 12);
    const ManifestCodec::DecodeResult tail = ManifestCodec::decode(truncated);
    MK_CHECK(!tail.complete);
    MK_CHECK(tail.truncated_tail);

    PointerRecord pointer;
    pointer.role = "primary";
    pointer.slot = 0;
    pointer.generation = 7;
    pointer.manifest_name = "manifest-7";
    pointer.manifest_size = encoded.size();
    pointer.manifest_crc32 = crc32_ieee(encoded);
    pointer.sequence = 42;
    const Bytes pointer_bytes = encode_pointer_record(pointer);
    const auto decoded_pointer = decode_pointer_record(pointer_bytes);
    MK_CHECK(decoded_pointer.has_value());
    MK_CHECK(decoded_pointer->manifest_name == "manifest-7");
    MK_CHECK(decoded_pointer->manifest_crc32 == pointer.manifest_crc32);

    Bytes bad_pointer = pointer_bytes;
    bad_pointer[10] ^= 0x01U;
    MK_CHECK(!decode_pointer_record(bad_pointer).has_value());
}

void test_manager_compaction_and_reopen() {
    mktest::TempDirectory directory("mk-core-compact");
    auto manager = ManifestManager::open(directory.path);
    MK_CHECK(manager->generation() == 1);

    constexpr std::uint64_t entry_count = 128;
    for (std::uint64_t id = 1; id <= entry_count; ++id) {
        manager->add_file(make_entry(id, static_cast<std::uint32_t>(id % 5)));
    }
    MK_CHECK(manager->sequence() == entry_count);
    MK_CHECK(manager->view().entries.size() == entry_count);

    const CompactionResult result = manager->compact();
    MK_CHECK(result.old_generation == 1);
    MK_CHECK(result.new_generation == 2);
    MK_CHECK(result.live_entries == entry_count);
    MK_CHECK(result.new_manifest_bytes < result.old_manifest_bytes);
    MK_CHECK(fsutil::exists(directory.path / "manifest-2"));
    MK_CHECK(fsutil::exists(directory.path / "pointer.primary"));
    MK_CHECK(fsutil::exists(directory.path / "pointer.backup"));

    auto reopened = ManifestManager::open(directory.path);
    const ManifestView view = reopened->view();
    MK_CHECK(view.generation == 2);
    MK_CHECK(view.sequence == entry_count);
    MK_CHECK(view.entries.size() == entry_count);

    const ManifestRecovery recovery(directory.path);
    const RecoveredManifest recovered = recovery.recover();
    MK_CHECK(recovered.state.find(64) != nullptr);
    MK_CHECK(recovered.state.find(64)->level == 64 % 5);
    MK_CHECK(recovered.source == RecoveredManifest::Source::PrimaryPointer);
}

void test_concurrent_readers_during_compaction() {
    mktest::TempDirectory directory("mk-core-concurrent");
    auto manager = ManifestManager::open(directory.path);
    constexpr std::uint64_t entry_count = 1000;
    for (std::uint64_t id = 1; id <= entry_count; ++id) manager->add_file(make_entry(id));

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<bool> read_failure{false};
    std::vector<std::thread> readers;
    for (int thread_index = 0; thread_index < 4; ++thread_index) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                const ManifestView view = manager->view();
                if (view.entries.size() != entry_count) {
                    read_failure.store(true, std::memory_order_relaxed);
                    break;
                }
                reads.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
        });
    }

    for (int round = 0; round < 12; ++round) {
        const CompactionResult result = manager->compact();
        MK_CHECK(result.live_entries == entry_count);
    }

    stop.store(true, std::memory_order_relaxed);
    for (std::thread& thread : readers) thread.join();
    MK_CHECK(!read_failure.load());
    MK_CHECK(reads.load() > 100);
    MK_CHECK(manager->view().entries.size() == entry_count);
}

void test_orphan_reconciliation() {
    mktest::TempDirectory directory("mk-core-reconcile");
    auto manager = ManifestManager::open(directory.path);

    constexpr int live_count = 20;
    for (int id = 1; id <= live_count; ++id) {
        const std::string name = mktest::data_file_name(static_cast<std::uint64_t>(id));
        const fs::path data_path = directory.path / name;
        mktest::write_bytes_file(data_path, "live-data-" + std::to_string(id));
        ManifestEntry entry = make_entry(static_cast<std::uint64_t>(id));
        entry.checksum = crc32_file(data_path);
        manager->add_file(entry);
    }

    for (int id = 0; id < 40; ++id) {
        mktest::write_bytes_file(directory.path / ("orphan-" + std::to_string(id) + ".sst"),
                                 "orphan");
    }
    std::filesystem::create_directories(directory.path / "data");
    mktest::write_bytes_file(directory.path / "data" / "nested-orphan.sst", "nested");
    mktest::write_bytes_file(directory.path / "abandoned.tmp", "temp");
    mktest::write_bytes_file(directory.path / "engine-config.txt", "keep-me");

    const ReconcileReport report = manager->reconcile_orphans();
    MK_CHECK(report.referenced_files_present == live_count);
    MK_CHECK(report.orphan_files_removed == 41);
    MK_CHECK(report.temporary_files_removed == 1);
    MK_CHECK(report.missing_referenced_files == 0);
    MK_CHECK(fsutil::exists(directory.path / mktest::data_file_name(1)));
    MK_CHECK(!fsutil::exists(directory.path / "orphan-0.sst"));
    MK_CHECK(!fsutil::exists(directory.path / "data" / "nested-orphan.sst"));
    MK_CHECK(!fsutil::exists(directory.path / "abandoned.tmp"));
    MK_CHECK(fsutil::exists(directory.path / "engine-config.txt"));
    MK_CHECK(fsutil::exists(directory.path / "reconcile.log"));

    ReconcileOptions second_options;
    second_options.write_audit_log = false;
    const ReconcileReport second = manager->reconcile_orphans(second_options);
    MK_CHECK(second.orphan_files_removed == 0);
    MK_CHECK(second.temporary_files_removed == 0);
}

void test_pointer_fallback_and_scan_recovery() {
    mktest::TempDirectory directory("mk-core-fallback");
    auto manager = ManifestManager::open(directory.path);
    for (std::uint64_t id = 1; id <= 50; ++id) manager->add_file(make_entry(id));
    manager->compact();
    MK_CHECK(fsutil::exists(directory.path / "manifest-2"));

    Bytes corrupted_manifest = fsutil::read_file(directory.path / "manifest-2");
    MK_CHECK(corrupted_manifest.size() > 120);
    corrupted_manifest[120] ^= 0xffU;
    fsutil::write_file_atomic(directory.path / "manifest-2", corrupted_manifest);
    mktest::write_bytes_file(directory.path / "pointer.primary", "corrupt-pointer-record");

    auto fallback = ManifestManager::open(directory.path);
    MK_CHECK(fallback->generation() == 1);
    MK_CHECK(fallback->view().entries.size() == 50);

    mktest::write_bytes_file(directory.path / "pointer.backup", "also-corrupt");
    fsutil::write_file_atomic(directory.path / "manifest-2",
                              fsutil::read_file(directory.path / "manifest-2"));
    auto scan = ManifestManager::open(directory.path);
    MK_CHECK(scan->generation() == 1);
}

void test_scan_selects_newest_valid_after_pointer_loss() {
    mktest::TempDirectory directory("mk-core-scan");
    auto manager = ManifestManager::open(directory.path);
    for (std::uint64_t id = 1; id <= 30; ++id) manager->add_file(make_entry(id));
    manager->compact();

    mktest::write_bytes_file(directory.path / "pointer.primary", "x");
    mktest::write_bytes_file(directory.path / "pointer.backup", "y");
    auto recovered = ManifestManager::open(directory.path);
    MK_CHECK(recovered->generation() == 2);
    MK_CHECK(recovered->view().entries.size() == 30);
}

void test_partial_append_tail_is_ignored() {
    mktest::TempDirectory directory("mk-core-tail");
    auto manager = ManifestManager::open(directory.path);
    for (std::uint64_t id = 1; id <= 10; ++id) manager->add_file(make_entry(id));

    const Bytes partial_frame(11, 0x5a);
    fsutil::append_file_durable(directory.path / "manifest-1", partial_frame);

    auto reopened = ManifestManager::open(directory.path);
    MK_CHECK(reopened->view().entries.size() == 10);
    MK_CHECK(reopened->sequence() == 10);
}

void test_manifest_generation_gc_keeps_two_latest() {
    mktest::TempDirectory directory("mk-core-gc");
    auto manager = ManifestManager::open(directory.path);
    for (int round = 0; round < 4; ++round) {
        const CompactionResult result = manager->compact();
        MK_CHECK(result.new_generation == static_cast<std::uint64_t>(round + 2));
    }
    const ManifestRecovery recovery(directory.path);
    MK_CHECK(recovery.manifest_files().size() == 2);
    MK_CHECK(fsutil::exists(directory.path / "manifest-4"));
    MK_CHECK(fsutil::exists(directory.path / "manifest-5"));
}

void test_missing_manifest_boot_fails_closed() {
    mktest::TempDirectory directory("mk-core-nomanifest");
    mktest::write_bytes_file(directory.path / "stray-data.sst", "orphan");
    bool thrown = false;
    try {
        ManifestManager::open(directory.path, OpenOptions{false});
    } catch (const ManifestError& error) {
        thrown = error.code() == ErrorCode::NoValidManifest;
    }
    MK_CHECK(thrown);
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        void (*function)();
    };
    const TestCase tests[] = {
        {"crc_and_codec_roundtrip", test_crc_and_codec_roundtrip},
        {"manager_compaction_and_reopen", test_manager_compaction_and_reopen},
        {"concurrent_readers_during_compaction", test_concurrent_readers_during_compaction},
        {"orphan_reconciliation", test_orphan_reconciliation},
        {"pointer_fallback_and_scan_recovery", test_pointer_fallback_and_scan_recovery},
        {"scan_selects_newest_valid_after_pointer_loss",
         test_scan_selects_newest_valid_after_pointer_loss},
        {"partial_append_tail_is_ignored", test_partial_append_tail_is_ignored},
        {"manifest_generation_gc_keeps_two_latest", test_manifest_generation_gc_keeps_two_latest},
        {"missing_manifest_boot_fails_closed", test_missing_manifest_boot_fails_closed},
    };

    for (const TestCase& test : tests) {
        std::cout << "[ RUN      ] " << test.name << '\n';
        try {
            test.function();
        } catch (const std::exception& error) {
            std::cerr << "[  FAILED  ] " << test.name << ": " << error.what() << '\n';
            return 1;
        }
        std::cout << "[       OK ] " << test.name << '\n';
    }
    std::cout << "All core tests passed; checks=" << g_checks << '\n';
    return 0;
}
