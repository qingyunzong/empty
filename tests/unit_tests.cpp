#include "wafl/wafl_engine.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

int g_failures = 0;

void expect(bool condition, const char* expression, const char* file, int line) {
    if (!condition) {
        ++g_failures;
        std::cerr << "ASSERT failed: " << expression << " at " << file << ':' << line << '\n';
    }
}

#define ASSERT_TRUE(condition) expect(static_cast<bool>(condition), #condition, __FILE__, __LINE__)
#define ASSERT_FALSE(condition) expect(!static_cast<bool>(condition), "!" #condition, __FILE__, __LINE__)
#define ASSERT_EQ(left, right) \
    expect((left) == (right), #left " == " #right, __FILE__, __LINE__)

wafl::Config testConfig(uint64_t blockCount = 8192) {
    wafl::Config config;
    config.blockSize = 1024;
    config.blockCount = blockCount;
    config.maxFiles = 8;
    return config;
}

std::vector<uint8_t> bytesWith(uint8_t value, size_t size) {
    return std::vector<uint8_t>(size, value);
}

void test_basic_cow_snapshot_and_reclaim() {
    wafl::MemoryBlockDevice device(8192, 1024);
    auto volume = wafl::WaflVolume::format(device, testConfig());
    const uint64_t file = volume->createFile();

    const std::vector<uint8_t> first = bytesWith(0x11, 4 * 1024);
    const std::vector<uint8_t> second = bytesWith(0x22, 4 * 1024);
    volume->write(file, 0, first.data(), first.size());
    volume->checkpoint();

    const uint32_t snapshot = volume->createSnapshot();
    ASSERT_EQ(snapshot, 1u);
    ASSERT_EQ(volume->snapshotReclaimableBytes(snapshot), 0u);

    volume->write(file, 0, second.data(), second.size());
    std::vector<uint8_t> activeActual(second.size());
    ASSERT_EQ(volume->read(file, 0, activeActual.data(), activeActual.size()), second.size());
    ASSERT_TRUE(std::memcmp(activeActual.data(), second.data(), second.size()) == 0);

    std::vector<uint8_t> snapshotActual(first.size());
    ASSERT_EQ(volume->readSnapshot(snapshot, file, 0, snapshotActual.data(), snapshotActual.size()),
              first.size());
    ASSERT_TRUE(std::memcmp(snapshotActual.data(), first.data(), first.size()) == 0);
    ASSERT_TRUE(volume->verify().ok);

    const uint64_t reclaimable = volume->snapshotReclaimableBytes(snapshot);
    ASSERT_TRUE(reclaimable > 0);
    const auto report = volume->deleteSnapshotWithReport(snapshot);
    ASSERT_EQ(report.reclaimedBytes, reclaimable);
    ASSERT_TRUE(volume->verify().ok);
    ASSERT_FALSE(volume->hasSnapshot(snapshot));
}

void test_all_31_slots_and_shuffled_deletion() {
    wafl::MemoryBlockDevice device(12288, 1024);
    auto volume = wafl::WaflVolume::format(device, testConfig(12288));
    const uint64_t file = volume->createFile();

    std::array<std::vector<uint8_t>, 32> expected;
    for (uint32_t slot = 1; slot <= 31; ++slot) {
        expected[slot] = bytesWith(static_cast<uint8_t>(slot * 7 + 1), 512);
        volume->write(file, 0, expected[slot].data(), expected[slot].size());
        ASSERT_EQ(volume->createSnapshot(), slot);
    }
    volume->checkpoint();
    ASSERT_EQ(volume->snapshots().size(), 31u);
    ASSERT_TRUE(volume->verify().ok);

    const std::vector<uint32_t> order = {31, 1, 16, 2, 30, 15, 10};
    for (uint32_t slot : order) {
        const uint64_t before = volume->snapshotReclaimableBytes(slot);
        const auto report = volume->deleteSnapshotWithReport(slot);
        ASSERT_EQ(report.reclaimedBytes, before);
        volume->checkpoint();
    }

    for (uint32_t slot = 1; slot <= 31; ++slot) {
        if (std::find(order.begin(), order.end(), slot) != order.end()) {
            ASSERT_FALSE(volume->hasSnapshot(slot));
            continue;
        }
        std::vector<uint8_t> actual(expected[slot].size());
        ASSERT_EQ(volume->readSnapshot(slot, file, 0, actual.data(), actual.size()),
                  expected[slot].size());
        ASSERT_TRUE(std::memcmp(actual.data(), expected[slot].data(), expected[slot].size()) == 0);
    }
    ASSERT_TRUE(volume->verify().ok);

    volume.reset();
    volume = wafl::WaflVolume::recover(device);
    ASSERT_EQ(volume->snapshots().size(), 24u);
    for (uint32_t slot = 1; slot <= 31; ++slot) {
        if (std::find(order.begin(), order.end(), slot) != order.end()) {
            continue;
        }
        std::vector<uint8_t> actual(expected[slot].size());
        volume->readSnapshot(slot, file, 0, actual.data(), actual.size());
        ASSERT_TRUE(std::memcmp(actual.data(), expected[slot].data(), expected[slot].size()) == 0);
    }
    ASSERT_TRUE(volume->verify().ok);
}

void test_truncate_preserves_snapshot() {
    wafl::MemoryBlockDevice device(8192, 1024);
    auto volume = wafl::WaflVolume::format(device, testConfig());
    const uint64_t file = volume->createFile();

    std::vector<uint8_t> original(8 * 1024);
    for (size_t i = 0; i < original.size(); ++i) {
        original[i] = static_cast<uint8_t>((i * 13 + 5) & 0xff);
    }
    volume->write(file, 0, original.data(), original.size());
    const uint32_t snapshot = volume->createSnapshot();

    const uint64_t newSize = 3 * 1024 + 10;
    volume->truncate(file, newSize);
    ASSERT_EQ(volume->fileSize(file), newSize);

    std::vector<uint8_t> activeActual(static_cast<size_t>(newSize));
    ASSERT_EQ(volume->read(file, 0, activeActual.data(), activeActual.size()), newSize);
    ASSERT_TRUE(std::memcmp(activeActual.data(), original.data(), activeActual.size()) == 0);

    std::vector<uint8_t> snapshotActual(original.size());
    ASSERT_EQ(volume->readSnapshot(snapshot, file, 0, snapshotActual.data(), snapshotActual.size()),
              original.size());
    ASSERT_TRUE(std::memcmp(snapshotActual.data(), original.data(), original.size()) == 0);
    ASSERT_TRUE(volume->verify().ok);

    volume->truncate(file, 0);
    ASSERT_EQ(volume->fileSize(file), 0u);
    uint8_t scratch = 0;
    ASSERT_EQ(volume->read(file, 0, &scratch, 1), 0u);
    std::vector<uint8_t> emptySnapshotActual(original.size());
    ASSERT_EQ(volume->readSnapshot(snapshot, file, 0, emptySnapshotActual.data(),
                                   emptySnapshotActual.size()),
              original.size());
    ASSERT_TRUE(std::memcmp(emptySnapshotActual.data(), original.data(), original.size()) == 0);
    ASSERT_TRUE(volume->verify().ok);

    const uint64_t reclaimable = volume->snapshotReclaimableBytes(snapshot);
    const auto report = volume->deleteSnapshotWithReport(snapshot);
    ASSERT_EQ(report.reclaimedBytes, reclaimable);
    ASSERT_TRUE(volume->verify().ok);
}

void test_power_loss_before_checkpoint_rolls_back() {
    wafl::MemoryBlockDevice device(8192, 1024);
    auto volume = wafl::WaflVolume::format(device, testConfig());
    const uint64_t file = volume->createFile();
    const std::vector<uint8_t> committed(1024, 0xAA);
    const std::vector<uint8_t> uncommitted(1024, 0x55);
    volume->write(file, 0, committed.data(), committed.size());
    const uint32_t snapshot = volume->createSnapshot();
    volume->checkpoint();

    volume->write(file, 0, uncommitted.data(), uncommitted.size());
    volume.reset();
    volume = wafl::WaflVolume::recover(device);

    std::vector<uint8_t> actual(committed.size());
    ASSERT_EQ(volume->read(file, 0, actual.data(), actual.size()), committed.size());
    ASSERT_TRUE(std::memcmp(actual.data(), committed.data(), committed.size()) == 0);
    std::vector<uint8_t> snapshotActual(committed.size());
    ASSERT_EQ(volume->readSnapshot(snapshot, file, 0, snapshotActual.data(), snapshotActual.size()),
              committed.size());
    ASSERT_TRUE(std::memcmp(snapshotActual.data(), committed.data(), committed.size()) == 0);
    ASSERT_TRUE(volume->verify().ok);
}

void test_corrupt_latest_superblock_uses_alternate_bank() {
    wafl::MemoryBlockDevice device(8192, 1024);
    auto volume = wafl::WaflVolume::format(device, testConfig());
    const uint64_t file = volume->createFile();

    const std::vector<uint8_t> first(512, 0x11);
    const std::vector<uint8_t> second(512, 0x22);
    volume->write(file, 0, first.data(), first.size());
    volume->checkpoint();
    ASSERT_EQ(volume->sequence(), 1u);
    ASSERT_EQ(volume->activeCheckpointBank(), 1u);

    volume->write(file, 0, second.data(), second.size());
    volume->checkpoint();
    ASSERT_EQ(volume->sequence(), 2u);
    ASSERT_EQ(volume->activeCheckpointBank(), 0u);
    volume.reset();

    const std::vector<uint8_t> corruption(1024, 0xee);
    device.writeBlock(0, corruption.data());

    auto recovered = wafl::WaflVolume::recover(device);
    ASSERT_EQ(recovered->sequence(), 1u);
    ASSERT_EQ(recovered->activeCheckpointBank(), 1u);

    std::vector<uint8_t> actual(first.size());
    ASSERT_EQ(recovered->read(file, 0, actual.data(), actual.size()), first.size());
    ASSERT_TRUE(std::memcmp(actual.data(), first.data(), first.size()) == 0);
    ASSERT_TRUE(recovered->verify().ok);
}

}  // namespace

int main() {
    try {
        test_basic_cow_snapshot_and_reclaim();
        test_all_31_slots_and_shuffled_deletion();
        test_truncate_preserves_snapshot();
        test_power_loss_before_checkpoint_rolls_back();
        test_corrupt_latest_superblock_uses_alternate_bank();
    } catch (const std::exception& error) {
        std::cerr << "Unit test aborted: " << error.what() << '\n';
        return 2;
    }
    if (g_failures != 0) {
        std::cerr << "WAFL unit tests failed with " << g_failures << " assertion failures\n";
        return 1;
    }
    std::cout << "WAFL unit tests passed\n";
    return 0;
}
