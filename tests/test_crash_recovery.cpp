#include "test_helpers.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_set>

using namespace dmsnap;
using namespace dmsnap_test;

namespace {

constexpr std::uint32_t kCs = 64;
constexpr std::uint32_t kM = 4;
constexpr std::uint64_t kOriginChunks = 12;
constexpr std::uint64_t kWritten = 10;  // 4 + 4 + 2 across 3 regions

void assertConverged(Snapshot& snapshot, ByteDevice& origin,
                     const std::string& context) {
    std::vector<std::uint8_t> viewed(kCs);
    std::vector<std::uint8_t> expected(kCs);

    for (std::uint64_t chunk = 0; chunk < kOriginChunks; ++chunk) {
        const bool redirected = snapshot.readChunk(chunk, viewed.data());
        fillSeed(expected.data(), kCs, chunk);
        CHECK_MSG(bytesEqual(viewed.data(), expected.data(), kCs),
                  context + " snapshot view mismatch at chunk " +
                      std::to_string(chunk));
        CHECK_MSG(redirected == (chunk < kWritten),
                  context + " redirect flag wrong at chunk " +
                      std::to_string(chunk));
    }
    for (std::uint64_t chunk = 0; chunk < kWritten; ++chunk) {
        CHECK_MSG(chunkMatches(origin, chunk, kCs, true),
                  context + " origin missing final write at chunk " +
                      std::to_string(chunk));
    }
    for (std::uint64_t chunk = kWritten; chunk < kOriginChunks; ++chunk) {
        CHECK_MSG(chunkMatches(origin, chunk, kCs, false),
                  context + " origin changed at untouched chunk " +
                      std::to_string(chunk));
    }
    CHECK_MSG(snapshot.exceptionCount() == kWritten,
              context + " exception count " +
                  std::to_string(snapshot.exceptionCount()));

    // Every committed COW data block must still hold the preserved seed.
    for (const LiveEntry& live : snapshot.store().orderedEntries()) {
        std::vector<std::uint8_t> data(kCs);
        snapshot.cowDevice().readBytes(
            static_cast<std::size_t>(live.slot.data_chunk) * kCs,
            data.data(), kCs);
        fillSeed(expected.data(), kCs, live.entry.old_chunk);
        CHECK_MSG(bytesEqual(data.data(), expected.data(), kCs),
                  context + " COW payload corrupt for old chunk " +
                      std::to_string(live.entry.old_chunk));
    }
}

void runWriteScript(Snapshot& snapshot) {
    std::vector<std::uint8_t> buffer(kCs);
    for (std::uint64_t chunk = 0; chunk < kWritten; ++chunk) {
        fillWrite(buffer.data(), kCs, chunk);
        snapshot.writeOriginChunk(chunk, buffer.data());
    }
}

template <typename Fn>
void withIterContext(int mode, int target, Fn&& body) {
    try {
        body();
    } catch (const minitest::CheckFailure&) {
        throw;
    } catch (const std::exception& error) {
        throw minitest::CheckFailure(
            "mode=" + std::to_string(mode) + " target=" +
            std::to_string(target) + ": " + error.what());
    }
}

}  // namespace

TEST_CASE(crash_write_phase_every_device_step_recovers) {
    for (int mode_index = 0; mode_index < 3; ++mode_index) {
        const CrashMode mode = static_cast<CrashMode>(mode_index);
        for (int target = 1; target <= 31; ++target) {
            withIterContext(mode_index, target, [&]() {
                auto origin_mem = makeSeededOrigin(kOriginChunks, kCs);
                MemoryByteDevice cow_mem(cowCapacityBytes(kCs, kM, 3));
                ExceptionStore::format(cow_mem, kCs, kM);

                CrashController controller;
                controller.target_ordinal = target;
                controller.mode = mode;
                CrashDevice origin_wrap(*origin_mem, controller, false);
                CrashDevice cow_wrap(cow_mem, controller, true);
                OriginVolume origin_volume(origin_wrap, kCs);

                auto snapshot = Snapshot::reopen(cow_wrap, origin_volume);
                try {
                    runWriteScript(*snapshot);
                } catch (const PowerLoss&) {
                    // Expected: power lost at the injected step.
                }

                // Simulate process restart: rebuild the engine from the same
                // persistent byte image and resume the idempotent script.
                snapshot.reset();
                controller.target_ordinal = -1;
                RecoveryReport report;
                auto restarted =
                    Snapshot::reopen(cow_wrap, origin_volume, &report);
                runWriteScript(*restarted);

                const std::string context =
                    "write-crash mode=" + std::to_string(mode_index) +
                    " target=" + std::to_string(target);
                assertConverged(*restarted, *origin_mem, context);
                CHECK_MSG(report.valid_entries <= kWritten,
                          context + " impossible recovered entry count");
            });
        }
    }
}

TEST_CASE(crash_merge_phase_every_step_resumes_idempotently) {
    for (int mode_index = 0; mode_index < 3; ++mode_index) {
        const CrashMode mode = static_cast<CrashMode>(mode_index);
        for (int target = 1; target <= 21; ++target) {
            withIterContext(mode_index, target, [&]() {
                auto origin_mem = makeSeededOrigin(kOriginChunks, kCs);
                MemoryByteDevice cow_mem(cowCapacityBytes(kCs, kM, 3));

                // Build a complete pre-merge state without faults.
                {
                    OriginVolume plain_origin(*origin_mem, kCs);
                    auto pre = Snapshot::create(cow_mem, plain_origin, kM);
                    runWriteScript(*pre);
                }
                auto expected_seed =
                    makeSeededOrigin(kOriginChunks, kCs);

                CrashController controller;
                controller.target_ordinal = target;
                controller.mode = mode;
                CrashDevice origin_wrap(*origin_mem, controller, false);
                CrashDevice cow_wrap(cow_mem, controller, true);
                OriginVolume origin_volume(origin_wrap, kCs);

                auto snapshot = Snapshot::reopen(cow_wrap, origin_volume);
                try {
                    snapshot->merge();
                } catch (const PowerLoss&) {
                    // Merge interrupted at an arbitrary durable step.
                }

                snapshot.reset();
                controller.target_ordinal = -1;
                RecoveryReport report;
                auto restarted =
                    Snapshot::reopen(cow_wrap, origin_volume, &report);

                // Resume merge exactly where it stopped.
                const std::size_t resumed = restarted->merge();
                CHECK_EQ(resumed, report.valid_entries);
                CHECK_EQ(restarted->exceptionCount(),
                         static_cast<std::size_t>(0));
                CHECK_EQ(restarted->merge(), static_cast<std::size_t>(0));

                // Already-merged blocks stay merged; the whole origin is back
                // to the seed image byte-for-byte.
                CHECK(bytesEqual(origin_mem->data(), expected_seed->data(),
                                 expected_seed->size()));
            });
        }
    }
}

TEST_CASE(file_backed_step_crash_with_full_restart_loop) {
    TempDir temp;
    for (int mode_index = 0; mode_index < 3; ++mode_index) {
        const CrashMode mode = static_cast<CrashMode>(mode_index);
        for (int target = 1; target <= 30; ++target) {
            withIterContext(mode_index, target, [&]() {
                const std::string tag = "f" + std::to_string(mode_index) +
                                        "_" + std::to_string(target);
                const auto dir = temp.subdir(tag);
                const std::string origin_path = (dir / "origin.bin").string();
                const std::string cow_path = (dir / "cow.bin").string();

                auto origin_file =
                    FileByteDevice::create(origin_path,
                                          kOriginChunks * kCs);
                std::vector<std::uint8_t> block(kCs);
                for (std::uint64_t chunk = 0; chunk < kOriginChunks; ++chunk) {
                    fillSeed(block.data(), kCs, chunk);
                    origin_file->writeBytes(
                        static_cast<std::size_t>(chunk) * kCs, block.data(),
                        kCs);
                }
                origin_file->flush();
                auto cow_file = FileByteDevice::create(
                    cow_path, cowCapacityBytes(kCs, kM, 3));
                ExceptionStore::format(*cow_file, kCs, kM);

                {
                    CrashController controller;
                    controller.target_ordinal = target;
                    controller.mode = mode;
                    CrashDevice origin_wrap(*origin_file, controller, false);
                    CrashDevice cow_wrap(*cow_file, controller, true);
                    OriginVolume origin_volume(origin_wrap, kCs);
                    auto snapshot =
                        Snapshot::reopen(cow_wrap, origin_volume);
                    try {
                        runWriteScript(*snapshot);
                    } catch (const PowerLoss&) {
                    }
                    snapshot.reset();
                }

                // Hard restart: close and reopen both backing files.
                origin_file->close();
                cow_file->close();
                auto origin_reopened =
                    FileByteDevice::openExisting(origin_path);
                auto cow_reopened = FileByteDevice::openExisting(cow_path);
                OriginVolume origin_volume(*origin_reopened, kCs);
                RecoveryReport report;
                auto restarted =
                    Snapshot::reopen(*cow_reopened, origin_volume, &report);
                runWriteScript(*restarted);

                const std::string context =
                    "file-crash mode=" + std::to_string(mode_index) +
                    " target=" + std::to_string(target);
                assertConverged(*restarted, *origin_reopened, context);

                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
            });
        }
    }
}

TEST_CASE(file_backed_merge_crash_restart_is_idempotent) {
    TempDir temp;
    const int targets[] = {1, 2, 3, 4, 5, 7, 9, 11, 13, 15, 17, 19, 20};
    for (int mode_index = 0; mode_index < 2; ++mode_index) {
        const CrashMode mode = static_cast<CrashMode>(mode_index);
        for (int target : targets) {
            withIterContext(mode_index, target, [&]() {
                const std::string tag = "m" + std::to_string(mode_index) +
                                        "_" + std::to_string(target);
                const auto dir = temp.subdir(tag);
                const std::string origin_path = (dir / "origin.bin").string();
                const std::string cow_path = (dir / "cow.bin").string();

                auto origin_file =
                    FileByteDevice::create(origin_path,
                                          kOriginChunks * kCs);
                auto seed_origin = makeSeededOrigin(kOriginChunks, kCs);
                origin_file->writeBytes(0, seed_origin->data(),
                                        kOriginChunks * kCs);
                origin_file->flush();
                auto cow_file = FileByteDevice::create(
                    cow_path, cowCapacityBytes(kCs, kM, 3));

                {
                    OriginVolume plain_origin(*origin_file, kCs);
                    auto pre = Snapshot::create(*cow_file, plain_origin, kM);
                    runWriteScript(*pre);
                }

                {
                    CrashController controller;
                    controller.target_ordinal = target;
                    controller.mode = mode;
                    CrashDevice origin_wrap(*origin_file, controller, false);
                    CrashDevice cow_wrap(*cow_file, controller, true);
                    OriginVolume origin_volume(origin_wrap, kCs);
                    auto snapshot =
                        Snapshot::reopen(cow_wrap, origin_volume);
                    try {
                        snapshot->merge();
                    } catch (const PowerLoss&) {
                    }
                }

                origin_file->close();
                cow_file->close();
                auto origin_reopened =
                    FileByteDevice::openExisting(origin_path);
                auto cow_reopened = FileByteDevice::openExisting(cow_path);
                OriginVolume origin_volume(*origin_reopened, kCs);
                auto restarted =
                    Snapshot::reopen(*cow_reopened, origin_volume);
                restarted->merge();

                std::vector<std::uint8_t> actual(kOriginChunks * kCs);
                origin_reopened->readBytes(0, actual.data(), actual.size());
                CHECK(bytesEqual(actual.data(), seed_origin->data(),
                                 actual.size()));
                CHECK_EQ(restarted->exceptionCount(),
                         static_cast<std::size_t>(0));

                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
            });
        }
    }
}

TEST_CASE(arbitrary_file_truncation_images_stay_recoverable) {
    TempDir temp;
    const std::string healthy_path = temp.file("healthy-cow.bin");
    constexpr std::uint64_t total_entries = 17;  // spans 5 regions

    {
        constexpr std::uint64_t trunc_origin_chunks = 20;
        MemoryByteDevice origin_mem(trunc_origin_chunks * kCs);
        for (std::uint64_t chunk = 0; chunk < trunc_origin_chunks; ++chunk) {
            std::vector<std::uint8_t> block(kCs);
            fillSeed(block.data(), kCs, chunk);
            origin_mem.writeBytes(
                static_cast<std::size_t>(chunk) * kCs, block.data(), kCs);
        }
        OriginVolume origin(origin_mem, kCs);
        auto cow_file =
            FileByteDevice::create(healthy_path,
                                   cowCapacityBytes(kCs, kM, 5));
        auto snapshot = Snapshot::create(*cow_file, origin, kM);
        std::vector<std::uint8_t> payload(kCs);
        for (std::uint64_t n = 0; n < total_entries; ++n) {
            fillWrite(payload.data(), kCs, n);
            snapshot->writeOriginChunk(n, payload.data());
        }
        snapshot.reset();
        cow_file->close();
    }

    const std::size_t image_size =
        std::filesystem::file_size(healthy_path);
    std::vector<std::size_t> cut_lengths;
    for (std::size_t length = kCs; length <= image_size; length += 23) {
        cut_lengths.push_back(length);
    }
    cut_lengths.push_back(image_size);
    cut_lengths.push_back(kCs * 3);
    cut_lengths.push_back(kCs * 7 + 16);

    int cuts_checked = 0;
    for (std::size_t cut : cut_lengths) {
        const std::string cut_path = temp.file("cut-" +
                                               std::to_string(cut) + ".bin");
        std::error_code ec;
        std::filesystem::copy_file(healthy_path, cut_path,
                                   std::filesystem::copy_options::overwrite_existing,
                                   ec);
        CHECK(!ec);

        auto device = FileByteDevice::openExisting(cut_path);
        RecoveryReport report;
        std::unique_ptr<ExceptionStore> store;
        try {
            store = ExceptionStore::open(*device, OpenOptions{}, &report);
        } catch (const std::exception& error) {
            throw minitest::CheckFailure(
                "truncation at " + std::to_string(cut) +
                " must open recoverably: " + error.what());
        }

        CHECK_MSG(store->entryCount() <= total_entries,
                  "cut " + std::to_string(cut));
        std::unordered_set<std::uint64_t> old_ids;
        for (const LiveEntry& live : store->orderedEntries()) {
            CHECK_MSG(old_ids.insert(live.entry.old_chunk).second,
                      "duplicate old chunk after truncation at " +
                          std::to_string(cut));
            CHECK_EQ(live.entry.new_chunk, live.slot.data_chunk);
        }

        // The recovered engine remains operable where geometry allows.
        try {
            SlotLocation slot = store->allocateSlot();
            store->appendRecord(slot, 1000 + cut % 100);
            CHECK(store->hasException(1000 + cut % 100));
            store->zeroRecord(slot);
        } catch (const DmsnapError&) {
            // Truncation removed all usable regions: rejection is acceptable.
        }
        ++cuts_checked;

        std::error_code remove_ec;
        std::filesystem::remove(cut_path, remove_ec);
    }
    CHECK_MSG(cuts_checked > 20, "expected many truncation cuts to be checked");
}
