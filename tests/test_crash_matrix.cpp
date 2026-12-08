#include <memory>
#include <string>
#include <vector>

#include "lsfs/block_device.hpp"
#include "lsfs/filesystem.hpp"

#include "test_framework.hpp"
#include "test_util.hpp"

using namespace lsfs;
using namespace lsfs_test;

namespace {

constexpr std::uint32_t MATRIX_BS = 128;
constexpr std::uint32_t MATRIX_BC = 256;

FilesystemConfig matrixConfig() {
    FilesystemConfig config;
    config.watermarkNumerator = 1;
    config.watermarkDenominator = 2;  // low watermark -> frequent compaction/split
    return config;
}

std::vector<Op> buildScript() {
    Rng rng(0xC0FFEE);
    std::vector<Op> ops;
    ops.push_back(Op::mkdir("/d1"));
    ops.push_back(Op::create("/d1/f0"));
    ops.push_back(Op::write("/d1/f0", 0, rng.bytes(16)));
    // Twelve entries in one directory force repeated compaction and chain
    // splits under the aggressive watermark.
    for (int i = 0; i < 12; ++i) {
        ops.push_back(Op::create("/d1/e" + std::to_string(i)));
    }
    ops.push_back(Op::write("/d1/f0", 4, rng.bytes(8)));
    ops.push_back(Op::truncate("/d1/f0", 5));
    ops.push_back(Op::mkdir("/d2"));
    ops.push_back(Op::create("/d2/g.bin"));
    ops.push_back(Op::write("/d2/g.bin", 0, rng.bytes(300)));
    ops.push_back(Op::unlink("/d1/e3"));
    ops.push_back(Op::create("/d1/last"));
    return ops;
}

std::uint64_t measureOperationBytes(const std::vector<Op>& ops, std::size_t index,
                                    const FilesystemConfig& config) {
    auto device = buildFixture(ops, index, MATRIX_BS, MATRIX_BC, config);
    FaultBlockDevice fault(*device);
    Filesystem fs(fault, config);
    CHECK_EQ(fs.mount(), LSFS_OK);
    fault.resetProgramCount();
    CHECK_EQ(applyOp(fs, ops[index]), LSFS_OK);
    return fault.programmedBytes();
}

}  // namespace

// Exhaustive power-cut matrix: for every operation in a mixed workload and
// every byte of that operation's program stream, cut the write and verify
// the remounted tree matches the model state before the operation.  Because
// the script crosses compaction and split thresholds, cuts land in commit,
// compaction and split byte streams as well.
TEST_CASE(crash_matrix_every_operation_byte) {
    const std::vector<Op> ops = buildScript();
    const FilesystemConfig config = matrixConfig();

    std::uint64_t totalCases = 0;
    std::uint64_t rolledBack = 0;
    std::uint64_t committed = 0;
    for (std::size_t i = 0; i < ops.size(); ++i) {
        Model prefix;
        for (std::size_t j = 0; j < i; ++j) prefix.apply(ops[j]);
        Model after = prefix;
        after.apply(ops[i]);

        const std::uint64_t length = measureOperationBytes(ops, i, config);
        CHECK(length > 0);

        for (std::uint64_t k = 0; k <= length; ++k) {
            const bool shouldCrash = (k < length);

            // Reproduce the cut with crash classification for a precise check.
            auto device = buildFixture(ops, i, MATRIX_BS, MATRIX_BC, config);
            FaultBlockDevice fault(*device);
            fault.armCutAtBytes(k);
            bool crashed = false;
            {
                Filesystem fs(fault, config);
                CHECK_EQ(fs.mount(), LSFS_OK);
                try {
                    int rc = applyOp(fs, ops[i]);
                    if (!shouldCrash) CHECK_EQ(rc, LSFS_OK);
                } catch (const PowerLoss&) {
                    crashed = true;
                }
            }
            if (crashed != shouldCrash) {
                std::printf("    classification mismatch op=%zu k=%llu "
                            "crashed=%d expected=%d L=%llu\n",
                            i, static_cast<unsigned long long>(k), crashed,
                            shouldCrash,
                            static_cast<unsigned long long>(length));
                CHECK(false);
            }

            Filesystem recovered(*device, config);
            CHECK_EQ(recovered.mount(), LSFS_OK);
            // Crash consistency oracle: a cut may leave the operation
            // unpublished (prefix) or fully published (after).  A truncated
            // tail whose missing bytes are 0xFF can still form a valid commit,
            // which is a legitimate "after" outcome.  Any hybrid state is a
            // failure.
            std::string detailPrefix;
            std::string detailAfter;
            const bool matchesPrefix = prefix.verify(recovered, detailPrefix);
            const bool matchesAfter = after.verify(recovered, detailAfter);
            if (!matchesPrefix && !matchesAfter) {
                std::printf("    model mismatch op=%zu (%s) k=%llu L=%llu\n"
                            "      prefix: %s\n      after : %s\n",
                            i, ops[i].path.c_str(),
                            static_cast<unsigned long long>(k),
                            static_cast<unsigned long long>(length),
                            detailPrefix.c_str(), detailAfter.c_str());
                CHECK(false);
            }
            if (matchesAfter) {
                ++committed;
                if (k == length) CHECK(matchesAfter);  // no-cut control
            } else {
                ++rolledBack;
            }
            std::string report;
            CHECK_EQ(recovered.checkConsistency(&report), LSFS_OK);
        }
        totalCases += length + 1;
        std::printf("    op %2zu %-28s stream=%4llu bytes\n", i,
                    ops[i].path.c_str(),
                    static_cast<unsigned long long>(length));
    }
    std::printf("    crash matrix total cut cases: %llu (rolled back=%llu, "
                "committed=%llu)\n",
                static_cast<unsigned long long>(totalCases),
                static_cast<unsigned long long>(rolledBack),
                static_cast<unsigned long long>(committed));
}

// After a torn commit leaves a non-erased tail in the active metadata block,
// remount and keep working: the next commit must transparently compact away
// the torn tail and all later state must persist.
TEST_CASE(crash_recovery_then_continue) {
    auto dev = makeDevice(128, 256);
    const FilesystemConfig config = matrixConfig();
    const std::vector<std::uint8_t> aData = Rng(123).bytes(50);
    {
        Filesystem fs(*dev, config);
        CHECK_EQ(fs.format(), LSFS_OK);
        CHECK_EQ(fs.mkdir("/d"), LSFS_OK);
        CHECK_EQ(fs.writeAll("/d/a", aData), LSFS_OK);
    }

    // Cut the /d/b create commit after 12 bytes (mid tag header/payload).
    {
        FaultBlockDevice fault(*dev);
        fault.armSingleCallPrefix(12);
        Filesystem fs(fault, config);
        CHECK_EQ(fs.mount(), LSFS_OK);
        bool crashed = false;
        try {
            CHECK_EQ(fs.createFile("/d/b"), LSFS_OK);
        } catch (const PowerLoss&) {
            crashed = true;
        }
        CHECK(crashed);
    }

    {
        Filesystem fs(*dev, config);
        CHECK_EQ(fs.mount(), LSFS_OK);
        std::vector<DirEntryInfo> entries;
        CHECK_EQ(fs.listDir("/d", entries), LSFS_OK);
        std::vector<std::string> names;
        for (const auto& e : entries) names.push_back(e.name);
        CHECK_EQ(names, std::vector<std::string>{"a"});
        std::vector<std::uint8_t> actualA;
        CHECK_EQ(fs.readAll("/d/a", actualA), LSFS_OK);
        CHECK_EQ(actualA, aData);

        // Continuing triggers compaction of the block with the torn tail.
        CHECK_EQ(fs.createFile("/d/b"), LSFS_OK);
        const std::vector<std::uint8_t> bData = Rng(456).bytes(70);
        CHECK_EQ(fs.writeAll("/d/b", bData), LSFS_OK);
        CHECK_EQ(fs.mkdir("/d/sub"), LSFS_OK);
        CHECK_EQ(fs.writeAll("/d/sub/c", Rng(789).bytes(120)), LSFS_OK);
        CHECK_EQ(fs.checkConsistency(), LSFS_OK);
    }

    Filesystem fs(*dev, config);
    CHECK_EQ(fs.mount(), LSFS_OK);
    std::vector<DirEntryInfo> entries;
    CHECK_EQ(fs.listDir("/d", entries), LSFS_OK);
    std::set<std::string> names;
    for (const auto& e : entries) names.insert(e.name);
    CHECK(names.count("a") == 1);
    CHECK(names.count("b") == 1);
    CHECK(names.count("sub") == 1);
    std::vector<std::uint8_t> actualA;
    CHECK_EQ(fs.readAll("/d/a", actualA), LSFS_OK);
    CHECK_EQ(actualA, aData);
    std::vector<std::uint8_t> actualB;
    CHECK_EQ(fs.readAll("/d/b", actualB), LSFS_OK);
    CHECK_EQ(actualB, Rng(456).bytes(70));  // Rng sequence is deterministic
    std::vector<std::uint8_t> actualC;
    CHECK_EQ(fs.readAll("/d/sub/c", actualC), LSFS_OK);
    CHECK_EQ(actualC, Rng(789).bytes(120));
    CHECK_EQ(fs.checkConsistency(), LSFS_OK);
}

LSFS_TEST_MAIN()
