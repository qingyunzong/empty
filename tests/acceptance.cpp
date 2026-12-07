#include "wafl/wafl_engine.hpp"

#include <array>
#include <cstring>
#include <iostream>
#include <random>
#include <vector>

namespace {

constexpr uint32_t kBlockSize = 1024;
constexpr uint64_t kBlockCount = 16384;
constexpr uint32_t kFileBlocks = 32;
constexpr size_t kFileBytes = static_cast<size_t>(kFileBlocks) * kBlockSize;
constexpr uint32_t kSnapshotCount = 31;
constexpr int kRandomWriteCount = 4000;
constexpr int kCrashWriteCount = 500;

int g_failures = 0;

void check(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        ++g_failures;
        std::cerr << "CHECK failed: " << expression << " at " << file << ':' << line << '\n';
    }
}

#define WAFL_CHECK(condition) check(static_cast<bool>(condition), #condition, __FILE__, __LINE__)

std::vector<uint8_t> deterministicPattern(uint64_t seed, size_t size) {
    std::vector<uint8_t> pattern(size);
    uint64_t state = seed * 0x9e3779b97f4a7c15ULL + 0xbf58476d1ce4e5b9ULL;
    for (size_t i = 0; i < size; ++i) {
        state += 0x9e3779b97f4a7c15ULL;
        uint64_t value = state;
        value ^= value >> 30;
        value *= 0xbf58476d1ce4e5b9ULL;
        value ^= value >> 27;
        value *= 0x94d049bb133111ebULL;
        value ^= value >> 31;
        pattern[i] = static_cast<uint8_t>(value >> 41) ^ static_cast<uint8_t>(i * 37u);
    }
    return pattern;
}

void checkConservation(const wafl::WaflVolume& volume, const char* phase) {
    const wafl::VerificationReport report = volume.verify();
    if (!report.ok) {
        ++g_failures;
        std::cerr << "Verification failed during " << phase << ":\n";
        for (const std::string& error : report.errors) {
            std::cerr << "  - " << error << '\n';
        }
    }

    const wafl::VolumeStats stats = volume.stats();
    WAFL_CHECK(stats.systemBlocks + stats.summaryOwnedBlocks + stats.freeBlocks ==
               stats.totalBlocks);
    WAFL_CHECK(stats.freeBlocks <= stats.dataBlocks);
    WAFL_CHECK(stats.summaryOwnedBlocks <= stats.dataBlocks);
    WAFL_CHECK(volume.sequence() == volume.activeCheckpointBank() ||
               (volume.sequence() & 1ULL) == volume.activeCheckpointBank());
}

void checkActiveContents(const wafl::WaflVolume& volume, uint64_t fileId,
                        const std::vector<uint8_t>& expected) {
    std::vector<uint8_t> actual(expected.size(), 0);
    const size_t readSize = volume.read(fileId, 0, actual.data(), actual.size());
    WAFL_CHECK(readSize == expected.size());
    WAFL_CHECK(volume.fileSize(fileId) == expected.size());
    if (readSize == expected.size()) {
        WAFL_CHECK(std::memcmp(actual.data(), expected.data(), expected.size()) == 0);
    }
}

void checkSnapshotContents(const wafl::WaflVolume& volume, uint32_t slot, uint64_t fileId,
                           const std::vector<uint8_t>& expected) {
    std::vector<uint8_t> actual(expected.size(), 0);
    const size_t readSize =
        volume.readSnapshot(slot, fileId, 0, actual.data(), actual.size());
    WAFL_CHECK(readSize == expected.size());
    WAFL_CHECK(volume.snapshotFileSize(slot, fileId) == expected.size());
    if (readSize == expected.size()) {
        WAFL_CHECK(std::memcmp(actual.data(), expected.data(), expected.size()) == 0);
    }
}

void checkAllLiveSnapshots(const wafl::WaflVolume& volume, uint64_t fileId,
                           const std::array<std::vector<uint8_t>, kSnapshotCount + 1>& expected) {
    for (uint32_t slot = 1; slot <= kSnapshotCount; ++slot) {
        if (volume.hasSnapshot(slot)) {
            checkSnapshotContents(volume, slot, fileId, expected[slot]);
        }
    }
}

void writeRandomRange(wafl::WaflVolume& volume, uint64_t fileId,
                      std::mt19937_64& rng, std::vector<uint8_t>* model) {
    const uint32_t blockIndex = static_cast<uint32_t>(rng() % kFileBlocks);
    const uint32_t inBlockOffset = static_cast<uint32_t>(rng() % (kBlockSize - 128));
    uint32_t length = static_cast<uint32_t>(1 + rng() % 128);
    if (inBlockOffset + length > kBlockSize) {
        length = kBlockSize - inBlockOffset;
    }

    std::vector<uint8_t> payload(length);
    for (uint8_t& byte : payload) {
        byte = static_cast<uint8_t>(rng() & 0xffU);
    }

    const uint64_t offset = static_cast<uint64_t>(blockIndex) * kBlockSize + inBlockOffset;
    volume.write(fileId, offset, payload.data(), payload.size());
    if (model != nullptr) {
        std::memcpy(model->data() + offset, payload.data(), payload.size());
    }
}

void runAcceptance() {
    wafl::Config config;
    config.blockSize = kBlockSize;
    config.blockCount = kBlockCount;
    config.maxFiles = 16;

    wafl::MemoryBlockDevice device(kBlockCount, kBlockSize);
    std::unique_ptr<wafl::WaflVolume> volume = wafl::WaflVolume::format(device, config);
    auto restart = [&]() {
        volume.reset();
        volume = wafl::WaflVolume::recover(device);
    };

    const uint64_t mainFile = volume->createFile();
    const uint64_t auxiliaryFile = volume->createFile();
    WAFL_CHECK(mainFile == 1);
    WAFL_CHECK(auxiliaryFile == 2);

    std::array<std::vector<uint8_t>, kSnapshotCount + 1> snapshotExpected;
    std::vector<uint8_t> activeExpected = deterministicPattern(1, kFileBytes);
    const std::array<uint8_t, 20> auxiliaryPayload = {'W', 'A', 'F', 'L', '-', 'R', 'O', 'O',
                                                       'T', '-', 'I', 'N', 'O', 'D', 'E',
                                                       '-', '4', '2', '\0', '\0'};

    volume->write(mainFile, 0, activeExpected.data(), activeExpected.size());
    volume->write(auxiliaryFile, 0, auxiliaryPayload.data(), auxiliaryPayload.size());
    volume->checkpoint();
    checkConservation(*volume, "initial CP");

    restart();
    checkActiveContents(*volume, mainFile, activeExpected);
    std::array<uint8_t, auxiliaryPayload.size()> auxiliaryActual{};
    WAFL_CHECK(volume->read(auxiliaryFile, 0, auxiliaryActual.data(), auxiliaryActual.size()) ==
               auxiliaryPayload.size());
    WAFL_CHECK(std::memcmp(auxiliaryActual.data(), auxiliaryPayload.data(),
                           auxiliaryPayload.size()) == 0);
    checkConservation(*volume, "restart after initial CP");

    for (uint32_t slot = 1; slot <= kSnapshotCount; ++slot) {
        snapshotExpected[slot] = deterministicPattern(1000 + slot, kFileBytes);
        volume->write(mainFile, 0, snapshotExpected[slot].data(), snapshotExpected[slot].size());
        activeExpected = snapshotExpected[slot];

        const uint32_t createdSlot = volume->createSnapshot();
        WAFL_CHECK(createdSlot == slot);

        if (slot % 8 == 0) {
            volume->checkpoint();
            checkConservation(*volume, "snapshot creation batch");
        }
    }
    volume->checkpoint();
    WAFL_CHECK(volume->snapshots().size() == kSnapshotCount);
    checkConservation(*volume, "31 full snapshots");

    restart();
    WAFL_CHECK(volume->snapshots().size() == kSnapshotCount);
    checkActiveContents(*volume, mainFile, snapshotExpected[31]);
    for (uint32_t slot = 1; slot <= kSnapshotCount; ++slot) {
        checkSnapshotContents(*volume, slot, mainFile, snapshotExpected[slot]);
    }
    checkConservation(*volume, "restart with 31 snapshots");
    std::cout << "Created and persisted 31 snapshots; all historical patterns match.\n";

    std::mt19937_64 rng(0x20261208ULL);
    for (int operation = 0; operation < kRandomWriteCount; ++operation) {
        writeRandomRange(*volume, mainFile, rng, &activeExpected);
        if ((operation + 1) % 500 == 0) {
            volume->checkpoint();
            checkConservation(*volume, "high-frequency overwrite CP");
            checkAllLiveSnapshots(*volume, mainFile, snapshotExpected);
        }
    }
    volume->checkpoint();
    checkActiveContents(*volume, mainFile, activeExpected);
    checkAllLiveSnapshots(*volume, mainFile, snapshotExpected);
    checkConservation(*volume, "after high-frequency overwrites");
    std::cout << "Completed " << kRandomWriteCount << " random COW overwrites.\n";

    restart();
    checkActiveContents(*volume, mainFile, activeExpected);
    checkAllLiveSnapshots(*volume, mainFile, snapshotExpected);
    checkConservation(*volume, "restart after random overwrite CP");

    std::vector<uint8_t> truncateModel = activeExpected;
    for (int operation = 0; operation < 240; ++operation) {
        const uint64_t newSize = rng() % (kFileBytes + 1);
        volume->truncate(mainFile, newSize);
        truncateModel.resize(static_cast<size_t>(newSize));
        if ((operation + 1) % 40 == 0) {
            checkConservation(*volume, "random truncate");
        }
    }
    volume->checkpoint();
    restart();
    checkActiveContents(*volume, mainFile, truncateModel);
    checkAllLiveSnapshots(*volume, mainFile, snapshotExpected);
    checkConservation(*volume, "after truncate stress");
    std::cout << "Completed 240 random truncate operations.\n";

    volume->write(mainFile, 0, activeExpected.data(), activeExpected.size());
    volume->checkpoint();
    const std::vector<uint8_t> committedActive = activeExpected;
    const uint64_t committedSequence = volume->sequence();

    const std::vector<uint32_t> deletionOrder = {
        1, 31, 16, 2, 30, 15, 3, 29, 14, 4, 28, 13, 5, 27, 12, 6};
    std::vector<uint32_t> deletedSlots = deletionOrder;
    for (uint32_t slot : deletionOrder) {
        const uint64_t reclaimableBefore = volume->snapshotReclaimableBytes(slot);
        const wafl::SnapshotDeletionReport report = volume->deleteSnapshotWithReport(slot);
        WAFL_CHECK(report.slot == slot);
        WAFL_CHECK(report.reclaimedBytes == reclaimableBefore);
        WAFL_CHECK(report.reclaimedBytes % kBlockSize == 0);
        volume->checkpoint();

        WAFL_CHECK(!volume->hasSnapshot(slot));
        checkAllLiveSnapshots(*volume, mainFile, snapshotExpected);
        checkConservation(*volume, "out-of-order snapshot deletion");
        std::cout << "Deleted snapshot " << slot << ": visited=" << report.visitedBlocks
                  << " reclaimedBlocks=" << report.reclaimedBlocks
                  << " reclaimedBytes=" << report.reclaimedBytes << '\n';
    }

    restart();
    checkActiveContents(*volume, mainFile, committedActive);
    checkAllLiveSnapshots(*volume, mainFile, snapshotExpected);
    checkConservation(*volume, "restart after shuffled deletions");
    WAFL_CHECK(volume->sequence() == committedSequence + deletionOrder.size());

    std::vector<uint8_t> crashModel = committedActive;
    for (int operation = 0; operation < kCrashWriteCount; ++operation) {
        writeRandomRange(*volume, mainFile, rng, &crashModel);
    }
    const uint64_t pendingReclaimable = volume->snapshotReclaimableBytes(10);
    const wafl::SnapshotDeletionReport pendingDelete = volume->deleteSnapshotWithReport(10);
    WAFL_CHECK(pendingDelete.reclaimedBytes == pendingReclaimable);
    WAFL_CHECK(!volume->hasSnapshot(10));

    volume.reset();
    volume = wafl::WaflVolume::recover(device);

    WAFL_CHECK(volume->sequence() == committedSequence + deletionOrder.size());
    WAFL_CHECK(volume->hasSnapshot(10));
    checkSnapshotContents(*volume, 10, mainFile, snapshotExpected[10]);
    checkActiveContents(*volume, mainFile, committedActive);
    checkAllLiveSnapshots(*volume, mainFile, snapshotExpected);
    checkConservation(*volume, "power-loss rollback before CP");
    std::cout << "Power-loss rollback restored uncommitted snapshot 10 and active CP image.\n";

    std::vector<uint8_t> finalModel = committedActive;
    for (int operation = 0; operation < 300; ++operation) {
        writeRandomRange(*volume, mainFile, rng, &finalModel);
    }
    volume->checkpoint();
    const uint64_t permanentReclaimable = volume->snapshotReclaimableBytes(10);
    const wafl::SnapshotDeletionReport permanentDelete = volume->deleteSnapshotWithReport(10);
    WAFL_CHECK(permanentDelete.reclaimedBytes == permanentReclaimable);
    volume->checkpoint();

    const uint32_t reusedSlot = volume->createSnapshot();
    WAFL_CHECK(reusedSlot == 1);
    std::vector<uint8_t> reusedExpected = finalModel;
    volume->checkpoint();

    restart();
    checkActiveContents(*volume, mainFile, finalModel);
    for (uint32_t slot = 1; slot <= kSnapshotCount; ++slot) {
        if (slot == 1) {
            checkSnapshotContents(*volume, slot, mainFile, reusedExpected);
        } else if (volume->hasSnapshot(slot)) {
            checkSnapshotContents(*volume, slot, mainFile, snapshotExpected[slot]);
        }
    }
    checkConservation(*volume, "final restart and slot reuse");

    const wafl::VolumeStats stats = volume->stats();
    std::cout << "FINAL_STATS totalBlocks=" << stats.totalBlocks
              << " systemBlocks=" << stats.systemBlocks
              << " summaryOwnedBlocks=" << stats.summaryOwnedBlocks
              << " freeBlocks=" << stats.freeBlocks
              << " activeOwnedBlocks=" << stats.activeOwnedBlocks
              << " liveSnapshots=" << stats.snapshots.size()
              << " sequence=" << volume->sequence()
              << " checkpointBank=" << volume->activeCheckpointBank() << '\n';
    WAFL_CHECK(stats.systemBlocks + stats.summaryOwnedBlocks + stats.freeBlocks ==
               stats.totalBlocks);
    WAFL_CHECK(volume->verify().ok);
}

}  // namespace

int main() {
    try {
        runAcceptance();
    } catch (const std::exception& error) {
        std::cerr << "Acceptance aborted by exception: " << error.what() << '\n';
        return 2;
    }

    if (g_failures != 0) {
        std::cerr << "WAFL acceptance failed with " << g_failures << " check failures\n";
        return 1;
    }
    std::cout << "WAFL acceptance scenario passed\n";
    return 0;
}
