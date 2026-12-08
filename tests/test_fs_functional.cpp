#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "lsfs/ctz.hpp"

#include "test_framework.hpp"
#include "test_util.hpp"

using namespace lsfs;
using namespace lsfs_test;

namespace {

constexpr std::uint32_t BIG_BS = 512;
constexpr std::uint32_t BIG_BC = 1024;
constexpr std::size_t BIG_SIZE = 140000;

std::vector<std::uint8_t> makeReference(std::size_t size, std::uint32_t seed) {
    Rng rng(seed);
    return rng.bytes(size);
}

void assertTreeInvariant(Filesystem& fs) {
    std::string report;
    CHECK_EQ(fs.checkConsistency(&report), LSFS_OK);
    const std::set<std::uint32_t> reachable = fs.collectReachableBlocks();
    CHECK_EQ(fs.allocator().usedCount(),
             static_cast<std::uint32_t>(reachable.size()));
}

}  // namespace

TEST_CASE(fs_format_and_tree_persistence) {
    auto dev = makeDevice(256, 256);
    {
        Filesystem fs(*dev);
        CHECK_EQ(fs.format(), LSFS_OK);
        CHECK_EQ(fs.mkdir("/etc"), LSFS_OK);
        CHECK_EQ(fs.mkdir("/etc/conf.d"), LSFS_OK);
        CHECK_EQ(fs.mkdir("/data"), LSFS_OK);
        CHECK_EQ(fs.createFile("/etc/hosts"), LSFS_OK);
        CHECK_EQ(fs.writeAll("/etc/hosts",
                             std::vector<std::uint8_t>{'1', '2', '3', '\n'}),
                 LSFS_OK);
        CHECK_EQ(fs.createFile("/data/log.bin"), LSFS_OK);
        CHECK_EQ(fs.mkdir("/etc"), LSFS_E_EXISTS);
        CHECK_EQ(fs.mkdir("/missing/child"), LSFS_E_NOTFOUND);
        CHECK_EQ(fs.createFile("/etc/hosts"), LSFS_E_EXISTS);
        assertTreeInvariant(fs);
    }

    // Remount from the raw device: full tree must survive.
    Filesystem fs(*dev);
    CHECK_EQ(fs.mount(), LSFS_OK);
    std::vector<DirEntryInfo> root;
    CHECK_EQ(fs.listDir("/", root), LSFS_OK);
    CHECK_EQ(root.size(), 2u);  // etc, data

    std::vector<DirEntryInfo> etc;
    CHECK_EQ(fs.listDir("/etc", etc), LSFS_OK);
    std::set<std::string> etcNames;
    for (const auto& e : etc) etcNames.insert(e.name);
    CHECK(etcNames.count("hosts") == 1);
    CHECK(etcNames.count("conf.d") == 1);

    std::vector<std::uint8_t> hosts;
    CHECK_EQ(fs.readAll("/etc/hosts", hosts), LSFS_OK);
    const std::vector<std::uint8_t> expectedHosts{'1', '2', '3', '\n'};
    CHECK_EQ(hosts, expectedHosts);

    std::vector<DirEntryInfo> conf;
    CHECK_EQ(fs.listDir("/etc/conf.d", conf), LSFS_OK);
    CHECK(conf.empty());

    assertTreeInvariant(fs);

    // Remove a file and an empty directory, remount, and verify blocks return.
    CHECK_EQ(fs.unlink("/etc/hosts"), LSFS_OK);
    CHECK_EQ(fs.rmdir("/etc/conf.d"), LSFS_OK);
    CHECK_EQ(fs.rmdir("/data"), LSFS_E_NOTEMPTY);  // contains log.bin
    CHECK_EQ(fs.unlink("/data/log.bin"), LSFS_OK);
    CHECK_EQ(fs.rmdir("/data"), LSFS_OK);
    CHECK_EQ(fs.rmdir("/etc"), LSFS_OK);
    assertTreeInvariant(fs);

    Filesystem fs2(*dev);
    CHECK_EQ(fs2.mount(), LSFS_OK);
    std::vector<DirEntryInfo> rootAfter;
    CHECK_EQ(fs2.listDir("/", rootAfter), LSFS_OK);
    CHECK(rootAfter.empty());
    const std::set<std::uint32_t> reachable = fs2.collectReachableBlocks();
    CHECK_EQ(reachable, (std::set<std::uint32_t>{0, 1}));
    CHECK_EQ(fs2.allocator().usedCount(), 2u);
}

TEST_CASE(fs_large_file_random_rw_vs_reference) {
    auto dev = makeDevice(BIG_BS, BIG_BC);
    const std::vector<std::uint8_t> reference = makeReference(BIG_SIZE, 0xABCDEF01u);

    {
        FilesystemConfig cfg;
        cfg.watermarkNumerator = 3;
        cfg.watermarkDenominator = 4;
        Filesystem fs(*dev, cfg);
        CHECK_EQ(fs.format(), LSFS_OK);
        CHECK_EQ(fs.createFile("/big.bin"), LSFS_OK);

        // Sequential chunked append via random-access writes (COW chain growth).
        constexpr std::size_t CHUNK = 4096;
        for (std::size_t off = 0; off < BIG_SIZE; off += CHUNK) {
            const std::size_t len = std::min(CHUNK, BIG_SIZE - off);
            CHECK_EQ(fs.writeAt("/big.bin", off, reference.data() + off, len),
                     LSFS_OK);
        }
        assertTreeInvariant(fs);
        const FsUsage usageAfterWrite = fs.usage();
        std::printf("    after big write: used=%u segments=%u files=%u\n",
                    usageAfterWrite.usedBlocks, usageAfterWrite.metadataPairSegments,
                    usageAfterWrite.fileCount);
        CHECK(usageAfterWrite.usedBlocks < BIG_BC * 3 / 4);

        // CTZ random locate must be logarithmic.
        std::uint32_t maxSteps = 0;
        Rng stepRng(99);
        for (int i = 0; i < 200; ++i) {
            const std::uint64_t off = stepRng.nextU32() % BIG_SIZE;
            std::uint32_t steps = 0;
            CHECK_EQ(fs.debugSeekSteps("/big.bin", off, steps), LSFS_OK);
            maxSteps = std::max(maxSteps, steps);
        }
        std::printf("    CTZ seek max steps on %zu-byte file: %u\n", BIG_SIZE,
                    maxSteps);
        // O(log N) descent with a small constant; device has <= BIG_BC blocks.
        CHECK(maxSteps <= 26u);
    }

    // Remount and compare the whole large file against the reference array.
    {
        Filesystem fs(*dev);
        CHECK_EQ(fs.mount(), LSFS_OK);
        std::vector<std::uint8_t> actual;
        CHECK_EQ(fs.readAll("/big.bin", actual), LSFS_OK);
        CHECK_EQ(actual.size(), BIG_SIZE);
        CHECK(actual == reference);

        // Random reads of arbitrary ranges.
        Rng rng(2024);
        for (int i = 0; i < 300; ++i) {
            const std::uint64_t off = rng.nextU32() % BIG_SIZE;
            const std::size_t len = 1 + rng.nextU32() % 2000;
            const std::size_t want =
                std::min<std::size_t>(len, BIG_SIZE - static_cast<std::size_t>(off));
            std::vector<std::uint8_t> buffer(want);
            std::size_t read = 0;
            CHECK_EQ(fs.readAt("/big.bin", off, buffer.data(), want, read),
                     LSFS_OK);
            CHECK_EQ(read, want);
            CHECK(std::memcmp(buffer.data(), reference.data() + off, want) == 0);
        }
        assertTreeInvariant(fs);
    }

    // Random writes against a live reference model, with periodic remounts.
    std::vector<std::uint8_t> model = reference;
    {
        Filesystem fs(*dev);
        CHECK_EQ(fs.mount(), LSFS_OK);
        Rng rng(777);
        for (int i = 0; i < 200; ++i) {
            const std::uint64_t off = rng.nextU32() % (BIG_SIZE - 1);
            const std::size_t len = 1 + rng.nextU32() % 256;
            const std::size_t realLen =
                std::min<std::size_t>(len, BIG_SIZE - static_cast<std::size_t>(off));
            std::vector<std::uint8_t> payload(realLen);
            for (std::size_t j = 0; j < realLen; ++j) {
                payload[j] = static_cast<std::uint8_t>(rng.nextU32() >> 8);
                model[off + j] = payload[j];
            }
            CHECK_EQ(fs.writeAt("/big.bin", off, payload.data(), payload.size()),
                     LSFS_OK);
            if (i % 25 == 24) {
                assertTreeInvariant(fs);
            }
        }
        assertTreeInvariant(fs);
        std::vector<std::uint8_t> actual;
        CHECK_EQ(fs.readAll("/big.bin", actual), LSFS_OK);
        CHECK(actual == model);
    }
    {
        Filesystem fs(*dev);
        CHECK_EQ(fs.mount(), LSFS_OK);
        std::vector<std::uint8_t> actual;
        CHECK_EQ(fs.readAll("/big.bin", actual), LSFS_OK);
        CHECK(actual == model);
        assertTreeInvariant(fs);
    }

    // Truncate down through several sizes; prefix must match the model.
    const std::uint64_t truncSizes[] = {90000, 50000, 10000, 1, 0};
    for (std::uint64_t newSize : truncSizes) {
        {
            Filesystem fs(*dev);
            CHECK_EQ(fs.mount(), LSFS_OK);
            CHECK_EQ(fs.truncate("/big.bin", newSize), LSFS_OK);
            model.resize(static_cast<std::size_t>(newSize));
            assertTreeInvariant(fs);
            std::vector<std::uint8_t> actual;
            CHECK_EQ(fs.readAll("/big.bin", actual), LSFS_OK);
            CHECK_EQ(actual.size(), static_cast<std::size_t>(newSize));
            CHECK(actual == model);
        }
        Filesystem fs(*dev);
        CHECK_EQ(fs.mount(), LSFS_OK);
        std::vector<std::uint8_t> actual;
        CHECK_EQ(fs.readAll("/big.bin", actual), LSFS_OK);
        CHECK(actual == model);
        assertTreeInvariant(fs);
    }

    // Re-extend after truncation and verify the new tail.
    const std::vector<std::uint8_t> tail = makeReference(4096, 0x55AA55AAu);
    {
        Filesystem fs(*dev);
        CHECK_EQ(fs.mount(), LSFS_OK);
        CHECK_EQ(fs.writeAt("/big.bin", 0, tail.data(), tail.size()), LSFS_OK);
        model.assign(tail.begin(), tail.end());
        std::vector<std::uint8_t> actual;
        CHECK_EQ(fs.readAll("/big.bin", actual), LSFS_OK);
        CHECK(actual == model);
        assertTreeInvariant(fs);
    }

    // Delete the big file: all its CTZ blocks must return to the allocator.
    {
        Filesystem fs(*dev);
        CHECK_EQ(fs.mount(), LSFS_OK);
        CHECK_EQ(fs.unlink("/big.bin"), LSFS_OK);
        assertTreeInvariant(fs);
        std::vector<DirEntryInfo> root;
        CHECK_EQ(fs.listDir("/", root), LSFS_OK);
        CHECK(root.empty());
        CHECK_EQ(fs.allocator().usedCount(), 2u);
    }
    Filesystem fs(*dev);
    CHECK_EQ(fs.mount(), LSFS_OK);
    CHECK_EQ(fs.allocator().usedCount(), 2u);
    CHECK_EQ(fs.collectReachableBlocks(), (std::set<std::uint32_t>{0, 1}));
}

// Repeated create/write/delete cycles must not leak physical blocks: the
// allocator high-water mark stays bounded and every block is reachable or free.
TEST_CASE(fs_block_no_leak_over_cycles) {
    auto dev = makeDevice(256, 512);
    Filesystem fs(*dev);
    CHECK_EQ(fs.format(), LSFS_OK);

    const std::vector<std::uint8_t> payload = makeReference(20000, 0x1234u);
    std::uint32_t maxUsed = 0;
    for (int cycle = 0; cycle < 30; ++cycle) {
        const std::string dir = "/cyc" + std::to_string(cycle);
        CHECK_EQ(fs.mkdir(dir), LSFS_OK);
        const std::string file = dir + "/f.bin";
        CHECK_EQ(fs.writeAll(file, payload), LSFS_OK);
        // Random COW writes churn the chain and free old suffix blocks.
        Rng rng(static_cast<std::uint32_t>(cycle + 1));
        for (int w = 0; w < 10; ++w) {
            const std::uint64_t off = rng.nextU32() % (payload.size() - 100);
            const std::vector<std::uint8_t> patch = rng.bytes(100);
            CHECK_EQ(fs.writeAt(file, off, patch.data(), patch.size()), LSFS_OK);
        }
        CHECK_EQ(fs.truncate(file, 1234), LSFS_OK);
        assertTreeInvariant(fs);
        maxUsed = std::max(maxUsed, fs.allocator().usedCount());

        CHECK_EQ(fs.unlink(file), LSFS_OK);
        CHECK_EQ(fs.rmdir(dir), LSFS_OK);
        assertTreeInvariant(fs);
        CHECK_EQ(fs.allocator().usedCount(), 2u);
    }
    std::printf("    max blocks used during 30 cycles: %u (device %u)\n",
                maxUsed, dev->blockCount());
    CHECK(maxUsed < dev->blockCount());

    // Remount after all cycles and confirm the on-disk image is back to root.
    Filesystem remount(*dev);
    CHECK_EQ(remount.mount(), LSFS_OK);
    CHECK_EQ(remount.allocator().usedCount(), 2u);
    CHECK_EQ(remount.checkConsistency(), LSFS_OK);
}

// Many entries in one directory force metadata-pair splitting; listing and
// every file's contents must survive remount with the chain intact.
TEST_CASE(fs_delete_survives_chain_compaction_and_split) {
    auto dev = makeDevice(128, 512);
    FilesystemConfig cfg;
    cfg.watermarkNumerator = 1;
    cfg.watermarkDenominator = 2;
    const int N = 24;
    {
        Filesystem fs(*dev, cfg);
        CHECK_EQ(fs.format(), LSFS_OK);
        CHECK_EQ(fs.mkdir("/d"), LSFS_OK);
        for (int i = 0; i < N; ++i) {
            const std::vector<std::uint8_t> data(
                20 + (i % 10), static_cast<std::uint8_t>(i));
            CHECK_EQ(fs.writeAll("/d/e" + std::to_string(i), data), LSFS_OK);
        }
        assertTreeInvariant(fs);

        // Delete entries whose UPSERTs live in early frozen segments.
        CHECK_EQ(fs.unlink("/d/e0"), LSFS_OK);
        CHECK_EQ(fs.unlink("/d/e5"), LSFS_OK);

        // Churn the active tail so repeated compactions fold tombstones.
        for (int k = 0; k < 12; ++k) {
            const std::string name = "/d/churn" + std::to_string(k);
            CHECK_EQ(fs.writeAll(name, Rng(static_cast<std::uint32_t>(k + 1))
                                            .bytes(30)),
                     LSFS_OK);
        }
        CHECK_EQ(fs.unlink("/d/churn0"), LSFS_OK);
        assertTreeInvariant(fs);

        std::vector<DirEntryInfo> entries;
        CHECK_EQ(fs.listDir("/d", entries), LSFS_OK);
        std::set<std::string> names;
        for (const auto& e : entries) names.insert(e.name);
        CHECK(names.count("e0") == 0);
        CHECK(names.count("e5") == 0);
        CHECK(names.count("churn0") == 0);
        CHECK(names.count("e1") == 1);
        CHECK(names.count("e23") == 1);
        CHECK(names.count("churn11") == 1);
    }

    // Remount: deletes must survive every compaction/split cycle.
    Filesystem fs(*dev, cfg);
    CHECK_EQ(fs.mount(), LSFS_OK);
    std::vector<DirEntryInfo> entries;
    CHECK_EQ(fs.listDir("/d", entries), LSFS_OK);
    std::set<std::string> names;
    for (const auto& e : entries) names.insert(e.name);
    CHECK_EQ(names.size(), static_cast<std::size_t>(N - 2 + 11));
    CHECK(names.count("e0") == 0);
    CHECK(names.count("e5") == 0);
    CHECK(names.count("churn0") == 0);
    for (int i = 0; i < N; ++i) {
        const std::string name = "e" + std::to_string(i);
        if (i == 0 || i == 5) {
            CHECK(names.count(name) == 0);
        } else {
            CHECK(names.count(name) == 1);
            std::vector<std::uint8_t> actual;
            CHECK_EQ(fs.readAll("/d/" + name, actual), LSFS_OK);
            const std::vector<std::uint8_t> expected(
                20 + (i % 10), static_cast<std::uint8_t>(i));
            CHECK_EQ(actual, expected);
        }
    }
    for (int k = 1; k < 12; ++k) {
        const std::string name = "churn" + std::to_string(k);
        CHECK(names.count(name) == 1);
        std::vector<std::uint8_t> actual;
        CHECK_EQ(fs.readAll("/d/" + name, actual), LSFS_OK);
        CHECK_EQ(actual, Rng(static_cast<std::uint32_t>(k + 1)).bytes(30));
    }
    assertTreeInvariant(fs);
}

TEST_CASE(fs_many_entries_forces_chain_split) {
    auto dev = makeDevice(128, 512);
    const int N = 60;
    {
        FilesystemConfig cfg;
        cfg.watermarkNumerator = 1;
        cfg.watermarkDenominator = 2;  // aggressive compaction/split
        Filesystem fs(*dev, cfg);
        CHECK_EQ(fs.format(), LSFS_OK);
        CHECK_EQ(fs.mkdir("/many"), LSFS_OK);
        for (int i = 0; i < N; ++i) {
            const std::string name = "/many/file_" + std::to_string(i);
            const std::vector<std::uint8_t> data(
                32 + (i % 40), static_cast<std::uint8_t>(i * 3 + 1));
            CHECK_EQ(fs.writeAll(name, data), LSFS_OK);
        }
        assertTreeInvariant(fs);
        const FsUsage usage = fs.usage();
        std::printf("    many-dir: pair segments=%u dirs=%u files=%u used=%u\n",
                    usage.metadataPairSegments, usage.directoryCount,
                    usage.fileCount, usage.usedBlocks);
        CHECK(usage.metadataPairSegments >= 3u);
    }
    Filesystem fs(*dev);
    CHECK_EQ(fs.mount(), LSFS_OK);
    std::vector<DirEntryInfo> entries;
    CHECK_EQ(fs.listDir("/many", entries), LSFS_OK);
    CHECK_EQ(static_cast<int>(entries.size()), N);
    for (int i = 0; i < N; ++i) {
        const std::string name = "/many/file_" + std::to_string(i);
        std::vector<std::uint8_t> actual;
        CHECK_EQ(fs.readAll(name, actual), LSFS_OK);
        const std::vector<std::uint8_t> expected(
            32 + (i % 40), static_cast<std::uint8_t>(i * 3 + 1));
        CHECK_EQ(actual, expected);
    }
    assertTreeInvariant(fs);
}

LSFS_TEST_MAIN()
