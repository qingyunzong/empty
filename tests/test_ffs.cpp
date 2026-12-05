// Comprehensive tests for the FFS cylinder-group core.
// Covers: bitmap/histogram engine, in-place extension, relocation/upgrade,
// no-cross-boundary allocation, OPT_TIME/OPT_SPACE switching and strategy
// selection, cluster allocation, indirect-block enforcement, ENOSPC and
// full-release bitmap/histogram zero-leak verification.

#include "ffs/ffs.h"

#include <cstdint>
#include <cstdio>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace ffscore;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                                       \
    do {                                                                                       \
        ++g_checks;                                                                            \
        if (!(condition)) {                                                                    \
            ++g_failures;                                                                      \
            std::printf("  CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #condition);         \
        }                                                                                      \
    } while (0)

#define CHECK_EQ(actual, expected)                                                            \
    do {                                                                                       \
        const auto check_actual = (actual);                                                    \
        const auto check_expected = (expected);                                                \
        ++g_checks;                                                                            \
        if (!(check_actual == check_expected)) {                                              \
            ++g_failures;                                                                      \
            std::printf("  CHECK_EQ failed %s:%d: %s != %s\n", __FILE__, __LINE__, #actual,    \
                        #expected);                                                            \
        }                                                                                      \
    } while (0)

Config makeConfig(uint32_t cg_count, uint32_t blocks_per_cg, uint32_t minfree_percent = 8,
                  uint32_t recovery_margin_percent = 2) {
    Config config;
    config.cg_count = cg_count;
    config.blocks_per_cg = blocks_per_cg;
    config.minfree_percent = minfree_percent;
    config.recovery_margin_percent = recovery_margin_percent;
    return config;
}

uint64_t deviceBytes(const Config& config) {
    return static_cast<uint64_t>(config.cg_count) * config.blocks_per_cg *
           config.frags_per_block * config.fragment_size;
}

void writePattern(MemoryDevice& device, uint64_t offset, uint32_t fragment_count,
                  uint8_t seed, uint32_t fragment_size) {
    std::vector<uint8_t> pattern(
        static_cast<std::size_t>(static_cast<uint64_t>(fragment_count) * fragment_size));
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<uint8_t>(seed + static_cast<uint8_t>(i & 0xFFu));
    }
    device.writeBytes(offset, pattern.data(), pattern.size());
}

bool checkPattern(const MemoryDevice& device, uint64_t offset, uint32_t fragment_count,
                  uint8_t seed, uint32_t fragment_size) {
    const std::vector<uint8_t>& storage = device.buffer();
    for (uint32_t fragment = 0; fragment < fragment_count; ++fragment) {
        for (uint32_t byte = 0; byte < fragment_size; ++byte) {
            const std::size_t index =
                static_cast<std::size_t>(static_cast<uint64_t>(fragment) * fragment_size + byte);
            const uint8_t expected =
                static_cast<uint8_t>(seed + static_cast<uint8_t>(index & 0xFFu));
            const std::size_t storage_index = static_cast<std::size_t>(offset + index);
            if (storage[storage_index] != expected) {
                return false;
            }
        }
    }
    return true;
}

// 1) Bitmap engine + 1..7 run histogram + best-fit bucket selection.
void testBitmapHistogramEngine() {
    std::printf("--- bitmap / histogram engine ---\n");
    FfsCore fs(makeConfig(1, 8));  // 1 CG x 8 blocks x 8 frags = 64 fragments
    CylinderGroup& cg = fs.cg(0);

    CHECK_EQ(fs.mode(), OptMode::Time);
    CHECK_EQ(fs.totalBlocks(), 8u);
    CHECK_EQ(fs.totalFragments(), 64u);
    CHECK_EQ(fs.freeBlocks(), 8u);
    CHECK_EQ(fs.freeFragments(), 64u);
    for (uint32_t length = 1; length < 8; ++length) {
        CHECK_EQ(cg.histogram()[length], 0u);
    }
    CHECK(fs.verifyInvariants());

    File first = fs.createFile();
    AppendResult r1 = fs.appendFragments(first, 3);
    CHECK(r1.ok());
    CHECK_EQ(r1.outcome, AppendOutcome::NewTail);
    CHECK(first.tail.valid());
    CHECK_EQ(first.tail.length, 3u);
    CHECK_EQ(first.tail.start.cg, 0u);
    CHECK_EQ(first.tail.start.block, 0u);
    CHECK_EQ(first.tail.start.frag, 0u);
    CHECK_EQ(cg.histogram()[5], 1u);  // residual run [3,8)
    for (uint32_t frag = 0; frag < 3; ++frag) {
        CHECK(!cg.fragmentFreeMap().test(frag));
    }
    for (uint32_t frag = 3; frag < 8; ++frag) {
        CHECK(cg.fragmentFreeMap().test(frag));
    }
    CHECK(!cg.blockFreeMap().test(0));
    CHECK_EQ(fs.freeFragments(), 61u);
    CHECK_EQ(fs.freeBlocks(), 7u);
    CHECK(fs.verifyInvariants());

    // Second 2-fragment request takes the best-fit bucket (run length 5).
    File second = fs.createFile();
    AppendResult r2 = fs.appendFragments(second, 2);
    CHECK(r2.ok());
    CHECK_EQ(r2.outcome, AppendOutcome::NewTail);
    CHECK_EQ(second.tail.start.frag, 3u);
    CHECK_EQ(second.tail.length, 2u);
    CHECK_EQ(cg.histogram()[3], 1u);  // residual [5,8)
    CHECK_EQ(cg.histogram()[5], 0u);
    CHECK(cg.fragmentFreeMap().test(5));
    CHECK(cg.fragmentFreeMap().test(6));
    CHECK(cg.fragmentFreeMap().test(7));
    CHECK(!cg.fragmentFreeMap().test(3));
    CHECK(!cg.fragmentFreeMap().test(4));
    CHECK(fs.verifyInvariants());

    // Engine-level bucket search on a standalone CG.
    CylinderGroup probe(0, 0, 4, 8);
    Location slot{};
    uint32_t run_length = 0;
    CHECK(!probe.findFragmentSlot(7, slot, &run_length));  // fresh: only full runs
    probe.allocateFragmentRangeLocal(0, 1);                // uses frag 0
    CHECK_EQ(probe.histogram()[7], 1u);                    // run [1,8)
    CHECK(probe.findFragmentSlot(7, slot, &run_length));
    CHECK_EQ(slot.frag, 1u);
    CHECK_EQ(run_length, 7u);
    CHECK_EQ(slot.frag + run_length, 8u);  // inside block boundary
    probe.allocateFragmentRangeLocal(slot.frag, 7);
    CHECK(probe.verifyInvariants());

    // Free fragments straddling a block boundary must never form a k-run.
    CylinderGroup edge(0, 0, 2, 8);
    edge.allocateFragmentRangeLocal(0, 5);        // block0: used [0,5), free [5,8)
    edge.allocateFragmentRangeLocal(8 + 3, 5);   // block1: used [3,8), free [0,3)
    CHECK_EQ(edge.histogram()[3], 2u);
    Location cross{};
    CHECK(!edge.findFragmentSlot(4, cross));  // no 4-run inside either block
    CHECK(edge.rangeFreeInBlock(0, 5, 3));
    CHECK(!edge.rangeFreeInBlock(0, 5, 4));   // [5,9) crosses boundary
    CHECK(edge.findFragmentSlot(3, cross, &run_length));
    CHECK(cross.frag + 3u <= 8u);
    CHECK(edge.verifyInvariants());
}

// 2a) In-place tail extension all the way to a full-block upgrade.
void testInPlaceExtensionAndUpgrade() {
    std::printf("--- in-place extension / in-place upgrade ---\n");
    Config config = makeConfig(1, 8);
    MemoryDevice device(deviceBytes(config));
    FfsCore fs(config, &device);

    File file = fs.createFile();
    AppendResult r0 = fs.appendFragments(file, 2);  // tail [0,2)
    CHECK(r0.ok());
    CHECK_EQ(r0.outcome, AppendOutcome::NewTail);
    writePattern(device, 0, 2, 0x10, config.fragment_size);

    AppendResult r1 = fs.appendFragments(file, 3);  // m=2 -> 5, successors free
    CHECK(r1.ok());
    CHECK_EQ(r1.outcome, AppendOutcome::InPlaceExtended);
    CHECK_EQ(file.tail.length, 5u);
    CHECK_EQ(file.tail.start.block, 0u);
    CHECK_EQ(file.tail.start.frag, 0u);
    CHECK(checkPattern(device, 0, 2, 0x10, config.fragment_size));  // data untouched
    CHECK_EQ(fs.cg(0).histogram()[3], 1u);  // residual [5,8)
    CHECK(fs.verifyInvariants());

    AppendResult r2 = fs.appendFragments(file, 3);  // 5 -> 8 == full block
    CHECK(r2.ok());
    CHECK_EQ(r2.outcome, AppendOutcome::UpgradedInPlace);
    CHECK(!file.tail.valid());
    CHECK_EQ(file.extents.size(), 1u);
    CHECK_EQ(file.extents[0].start_block, 0u);
    CHECK_EQ(file.extents[0].block_count, 1u);
    CHECK_EQ(file.dataFragmentCount(config.frags_per_block), 8u);
    for (uint32_t length = 1; length < 8; ++length) {
        CHECK_EQ(fs.cg(0).histogram()[length], 0u);
    }
    CHECK(!fs.cg(0).blockFreeMap().test(0));
    CHECK(checkPattern(device, 0, 2, 0x10, config.fragment_size));
    CHECK(fs.verifyInvariants());

    fs.releaseFile(file);
    CHECK(fs.verifyEmpty());
}

// 2b) Growth that would cross a block boundary triggers relocation and the
// relocated tail still respects the boundary; later it upgrades in place.
void testCrossBlockBoundaryGrowth() {
    std::printf("--- cross-block boundary growth / relocation ---\n");
    FfsCore fs(makeConfig(1, 8));

    File owner = fs.createFile();
    CHECK(fs.appendFragments(owner, 6).ok());  // owner tail [0,6) in block 0

    File atEnd = fs.createFile();
    AppendResult r = fs.appendFragments(atEnd, 2);  // best bucket -> [6,8)
    CHECK(r.ok());
    CHECK_EQ(atEnd.tail.start.frag, 6u);
    CHECK_EQ(atEnd.tail.length + atEnd.tail.start.frag, 8u);

    // Append 1: naive extension would reach fragment 9 (cross boundary).
    r = fs.appendFragments(atEnd, 1);  // m=2 -> target 3
    CHECK(r.ok());
    CHECK_EQ(r.outcome, AppendOutcome::RelocatedTail);
    CHECK_EQ(atEnd.tail.start.cg, 0u);
    CHECK_EQ(atEnd.tail.start.block, 1u);  // moved to next whole... carved block
    CHECK_EQ(atEnd.tail.start.frag, 0u);
    CHECK_EQ(atEnd.tail.length, 3u);
    CHECK(atEnd.tail.start.frag + atEnd.tail.length <= 8u);
    CHECK_EQ(fs.cg(0).histogram()[2], 1u);  // old [6,8) freed next to owner [0,6)
    CHECK(fs.verifyInvariants());

    // New tail [0,3) has free successors [3,8): grow 3 -> full block upgrade.
    r = fs.appendFragments(atEnd, 5);  // 3 -> 8
    CHECK(r.ok());
    CHECK_EQ(r.outcome, AppendOutcome::UpgradedInPlace);
    CHECK(!atEnd.tail.valid());
    CHECK_EQ(atEnd.extents.size(), 1u);
    CHECK_EQ(atEnd.extents[0].start_block, 1u);
    CHECK(fs.verifyInvariants());

    fs.releaseFile(owner);
    fs.releaseFile(atEnd);
    CHECK(fs.verifyEmpty());
}

// 2c) Remote relocation with data migration, old-run release and later upgrade;
// plus relocate-to-fresh-whole-block upgrade when in-place fill is impossible.
void testRelocationMigrationAndUpgrade() {
    std::printf("--- relocation migration + whole-block upgrade ---\n");
    Config config = makeConfig(2, 8);
    MemoryDevice device(deviceBytes(config));
    FfsCore fs(config, &device);

    File moving = fs.createFile();
    CHECK(fs.appendFragments(moving, 3).ok());  // tail cg0 block0 frag0 len3
    writePattern(device, 0, 3, 0xA5, config.fragment_size);

    File blocker = fs.createFile();
    AppendResult rb = fs.appendFragments(blocker, 5);  // consumes run [3,8)
    CHECK(rb.ok());
    CHECK_EQ(blocker.tail.start.frag, 3u);
    CHECK_EQ(blocker.tail.length, 5u);
    writePattern(device, 3u * config.fragment_size, 5, 0x5A, config.fragment_size);

    // moving m=3 append 2 -> target 5; successors [3,5) belong to blocker.
    AppendResult r = fs.appendFragments(moving, 2);
    CHECK(r.ok());
    CHECK_EQ(r.outcome, AppendOutcome::RelocatedTail);
    CHECK_EQ(moving.relocations, 1u);
    CHECK_EQ(moving.tail.start.cg, 0u);
    CHECK_EQ(moving.tail.start.block, 1u);  // carved from free block 1
    CHECK_EQ(moving.tail.start.frag, 0u);
    CHECK_EQ(moving.tail.length, 5u);

    // Migrated payload is intact at the new fragment location (block 1).
    const uint64_t new_offset = 1u * config.frags_per_block * config.fragment_size;
    CHECK(checkPattern(device, new_offset, 3, 0xA5, config.fragment_size));
    // Blocker payload untouched.
    CHECK(checkPattern(device, 3u * config.fragment_size, 5, 0x5A, config.fragment_size));

    const CylinderGroup& cg0 = fs.cg(0);
    for (uint32_t frag = 0; frag < 3; ++frag) {
        CHECK(cg0.fragmentFreeMap().test(frag));  // old tail released
    }
    for (uint32_t frag = 3; frag < 8; ++frag) {
        CHECK(!cg0.fragmentFreeMap().test(frag));  // blocker still allocated
    }
    // Two length-3 runs: freed old run [0,3) in block0 and residual [5,8) in block1.
    CHECK_EQ(cg0.histogram()[3], 2u);
    CHECK(fs.verifyInvariants());

    // Extend relocated tail 5 -> 8 in place and upgrade to a whole block.
    AppendResult r2 = fs.appendFragments(moving, 3);
    CHECK(r2.ok());
    CHECK_EQ(r2.outcome, AppendOutcome::UpgradedInPlace);
    CHECK_EQ(moving.extents.size(), 1u);
    CHECK_EQ(moving.extents[0].start_block, 1u);
    CHECK_EQ(cg0.histogram()[3], 1u);  // only block0's freed run remains
    CHECK(checkPattern(device, new_offset, 3, 0xA5, config.fragment_size));
    CHECK(fs.verifyInvariants());

    fs.releaseFile(moving);
    fs.releaseFile(blocker);
    CHECK(fs.verifyEmpty());

    // Relocate-upgrade: tail m=2 is blocked from filling to 8; it migrates to
    // a fresh aligned whole block and the old fragments are released.
    FfsCore fs2(makeConfig(1, 8));
    File growing = fs2.createFile();
    CHECK(fs2.appendFragments(growing, 2).ok());  // [0,2), residual bucket 6
    File occupant = fs2.createFile();
    CHECK(fs2.appendFragments(occupant, 6).ok());  // takes [2,8), block full

    AppendResult up = fs2.appendFragments(growing, 6);  // 2 -> 8
    CHECK(up.ok());
    CHECK_EQ(up.outcome, AppendOutcome::UpgradedRelocated);
    CHECK_EQ(growing.relocations, 1u);
    CHECK(!growing.tail.valid());
    CHECK_EQ(growing.extents.size(), 1u);
    CHECK_EQ(growing.extents[0].start_block, 1u);  // block 0 fully occupied
    CHECK_EQ(fs2.cg(0).histogram()[2], 1u);       // released [0,2) run
    CHECK(fs2.verifyInvariants());

    fs2.releaseFile(growing);
    fs2.releaseFile(occupant);
    CHECK(fs2.verifyEmpty());
}

// 3) Automatic OPT_TIME -> OPT_SPACE transition below minfree and back after
// recovery, including hysteresis.
void testPolicyAutoSwitch() {
    std::printf("--- automatic policy switching ---\n");

    // 1 CG x 10 blocks x 8 frags = 80 fragments; minfree 10%, no margin.
    FfsCore fs(makeConfig(1, 10, 10, 0));
    CHECK_EQ(fs.mode(), OptMode::Time);

    std::vector<File> files;
    files.reserve(73);
    for (uint32_t i = 0; i < 73; ++i) {
        File file = fs.createFile();
        AppendResult r = fs.appendFragments(file, 1);
        CHECK(r.ok());
        files.push_back(std::move(file));
    }
    CHECK_EQ(fs.freeFragments(), 7u);  // 7/80 = 8.75% < 10%
    CHECK_EQ(fs.mode(), OptMode::Space);
    CHECK_EQ(fs.autoSwitchCount(), 1u);
    CHECK(fs.verifyInvariants());

    // Releasing one fragment already restores the >=10% threshold (free=8).
    fs.releaseFile(files[0]);
    CHECK_EQ(fs.freeFragments(), 8u);
    CHECK_EQ(fs.mode(), OptMode::Time);
    CHECK_EQ(fs.autoSwitchCount(), 2u);
    fs.releaseFile(files[1]);
    CHECK_EQ(fs.freeFragments(), 9u);
    CHECK_EQ(fs.mode(), OptMode::Time);

    for (uint32_t i = 2; i < files.size(); ++i) {
        fs.releaseFile(files[i]);
    }
    CHECK_EQ(fs.freeFragments(), 80u);
    CHECK(fs.verifyEmpty());

    // Hysteresis: switch at <8% (free <= 6), recover only at >=10% (free>=8).
    FfsCore fs_hyst(makeConfig(1, 10, 8, 2));
    std::vector<File> more;
    more.reserve(74);
    for (uint32_t i = 0; i < 74; ++i) {
        File file = fs_hyst.createFile();
        CHECK(fs_hyst.appendFragments(file, 1).ok());
        more.push_back(std::move(file));
    }
    CHECK_EQ(fs_hyst.freeFragments(), 6u);  // 6/80 = 7.5% < 8%
    CHECK_EQ(fs_hyst.mode(), OptMode::Space);
    fs_hyst.releaseFile(more[0]);
    CHECK_EQ(fs_hyst.freeFragments(), 7u);  // 8.75%: below recovery 10%
    CHECK_EQ(fs_hyst.mode(), OptMode::Space);
    fs_hyst.releaseFile(more[1]);
    CHECK_EQ(fs_hyst.freeFragments(), 8u);  // 10%: recovered
    CHECK_EQ(fs_hyst.mode(), OptMode::Time);
    for (uint32_t i = 2; i < more.size(); ++i) {
        fs_hyst.releaseFile(more[i]);
    }
    CHECK(fs_hyst.verifyEmpty());
}

// 4) Policy strategy differences: OPT_TIME prefers same-CG locality, OPT_SPACE
// picks the globally tightest best-fit run (fragments and block runs).
void testPolicySelectionStrategies() {
    std::printf("--- OPT_TIME vs OPT_SPACE selection ---\n");
    FfsCore fs(makeConfig(2, 8));

    // Seed histogram state through the public CG engine primitives.
    fs.cg(0).allocateFragmentRangeLocal(0, 2);   // cg0 block0: run [2,8) len6
    fs.cg(1).allocateFragmentRangeLocal(0, 5);   // cg1 block0: run [5,8) len3
    CHECK_EQ(fs.cg(0).histogram()[6], 1u);
    CHECK_EQ(fs.cg(1).histogram()[3], 1u);

    Location slot{};
    CHECK(fs.findFragmentSlot(3, nullptr, OptMode::Time, slot));
    CHECK_EQ(slot.cg, 0u);  // TIME defaults to first CG locality
    CHECK_EQ(slot.frag, 2u);

    File cg1_hint = fs.createFile();
    cg1_hint.tail.start = Location{1, 8, 0};
    cg1_hint.tail.length = 1;
    CHECK(fs.findFragmentSlot(3, &cg1_hint, OptMode::Time, slot));
    CHECK_EQ(slot.cg, 1u);  // TIME follows the owning file's CG
    CHECK_EQ(slot.frag, 5u);  // cg1's length-3 run is [5,8)

    CHECK(fs.findFragmentSlot(3, nullptr, OptMode::Space, slot));
    CHECK_EQ(slot.cg, 1u);  // SPACE picks bucket L=3 over cg0's L=6
    CHECK_EQ(slot.block, 8u);
    CHECK_EQ(slot.frag, 5u);  // tightest global run starts at fragment 5

    File cg0_hint = fs.createFile();
    cg0_hint.tail.start = Location{0, 0, 0};
    cg0_hint.tail.length = 2;
    CHECK(fs.findFragmentSlot(3, &cg0_hint, OptMode::Space, slot));
    CHECK_EQ(slot.cg, 1u);  // SPACE ignores locality for global best fit
    CHECK_EQ(slot.frag, 5u);
    CHECK(fs.verifyInvariants());

    // Block/cluster run strategy on a fresh volume.
    FfsCore blocks_fs(makeConfig(2, 8));
    File cluster_owner = blocks_fs.createFile();
    Extent first = blocks_fs.allocateCluster(cluster_owner, 3);  // cg0 blocks 0..2
    CHECK(first.valid());
    CHECK_EQ(first.start_block, 0u);

    Extent chosen{};
    CHECK(blocks_fs.findBlockSlot(2, nullptr, OptMode::Time, chosen));
    CHECK_EQ(chosen.start_block, 3u);  // first-fit in preferred cg0

    Extent second = blocks_fs.allocateCluster(cluster_owner, 3);  // cg0 blocks 3..5
    CHECK_EQ(second.start_block, 3u);
    // cg0 now has a free run of length 2 (blocks 6..7); cg1 has length 8.
    File cg1_hint_file = blocks_fs.createFile();
    cg1_hint_file.extents.push_back(Extent{8, 1});
    CHECK(blocks_fs.findBlockSlot(2, &cg1_hint_file, OptMode::Time, chosen));
    CHECK_EQ(chosen.start_block, 8u);  // TIME keeps locality in hint's CG
    CHECK(blocks_fs.findBlockSlot(2, &cg1_hint_file, OptMode::Space, chosen));
    CHECK_EQ(chosen.start_block, 6u);  // SPACE best-fits the tight cg0 run
    CHECK(blocks_fs.verifyInvariants());
}

// 5) Contiguous cluster allocation never crosses a CG boundary and exhausts.
void testClusterAllocation() {
    std::printf("--- contiguous cluster allocation ---\n");
    FfsCore fs(makeConfig(2, 4));  // 2 CG x 4 blocks = 8 blocks
    File file = fs.createFile();

    Extent e1 = fs.allocateCluster(file, 3);
    CHECK(e1.valid());
    CHECK_EQ(e1.start_block, 0u);
    CHECK_EQ(e1.block_count, 3u);
    CHECK(!fs.cg(0).blockFreeMap().test(0));
    CHECK(!fs.cg(0).blockFreeMap().test(1));
    CHECK(!fs.cg(0).blockFreeMap().test(2));
    CHECK(fs.cg(0).blockFreeMap().test(3));
    CHECK_EQ(fs.freeBlocks(), 5u);

    Extent e2 = fs.allocateCluster(file, 1);
    CHECK_EQ(e2.start_block, 3u);  // fills cg0
    CHECK_EQ(fs.freeBlocks(), 4u);

    Extent e3 = fs.allocateCluster(file, 2);  // cg0 full -> spills to cg1
    CHECK_EQ(e3.start_block, 4u);
    CHECK_EQ(e3.block_count, 2u);

    for (const Extent& extent : file.extents) {
        const uint32_t offset_in_cg = extent.start_block % fs.config().blocks_per_cg;
        CHECK(offset_in_cg + extent.block_count <= fs.config().blocks_per_cg);
    }

    Extent e4 = fs.allocateCluster(file, 2);
    CHECK_EQ(e4.start_block, 6u);
    CHECK_EQ(fs.freeBlocks(), 0u);

    Extent exhausted = fs.allocateCluster(file, 1);
    CHECK(!exhausted.valid());
    CHECK(fs.verifyInvariants());

    fs.releaseFile(file);
    CHECK(fs.verifyEmpty());
}

// 6) An indirect-bearing file forces whole-block upgrade of its tail and all
// later appends consume whole blocks only; release leaks nothing.
void testIndirectBlockForcesWholeBlock() {
    std::printf("--- indirect block forces whole-block allocation ---\n");
    Config config = makeConfig(2, 8);
    MemoryDevice device(deviceBytes(config));
    FfsCore fs(config, &device);

    File file = fs.createFile();
    CHECK(fs.appendFragments(file, 4).ok());  // tail cg0 block0 [0,4)
    writePattern(device, 0, 4, 0x77, config.fragment_size);

    uint32_t indirect_block = fs.attachIndirectBlock(file);
    CHECK(indirect_block != kInvalidId);
    CHECK(file.has_indirect);
    CHECK_EQ(file.indirect_blocks.size(), 1u);
    CHECK_EQ(file.indirect_blocks[0], indirect_block);
    CHECK(!file.tail.valid());  // fragment tail forcibly upgraded
    CHECK_EQ(file.extents.size(), 1u);
    const uint64_t migrated_offset =
        static_cast<uint64_t>(file.extents[0].start_block) * config.frags_per_block *
        config.fragment_size;
    CHECK(checkPattern(device, migrated_offset, 4, 0x77, config.fragment_size));
    // Old partial block merged back into a wholly free block after tail release.
    CHECK(fs.cg(0).blockFreeMap().test(0));
    CHECK_EQ(fs.cg(0).histogram()[4], 0u);
    CHECK(fs.verifyInvariants());

    AppendResult r1 = fs.appendFragments(file, 3);  // ceil(3/8) = 1 block
    CHECK(r1.ok());
    CHECK_EQ(r1.outcome, AppendOutcome::IndirectBlocks);
    CHECK_EQ(r1.blocks_allocated, 1u);
    CHECK(!file.tail.valid());

    AppendResult r2 = fs.appendFragments(file, 7);  // still one whole block
    CHECK(r2.ok());
    CHECK_EQ(r2.blocks_allocated, 1u);
    CHECK(!file.tail.valid());
    CHECK_EQ(file.extents.size(), 3u);  // migrated tail + 2 append blocks
    CHECK(fs.verifyInvariants());

    fs.releaseFile(file);
    CHECK(fs.verifyEmpty());
}

// 7) Exhaustion returns NoSpace without corrupting maps; release cleans up.
void testExhaustion() {
    std::printf("--- allocation exhaustion ---\n");
    FfsCore fs(makeConfig(1, 2));  // 2 blocks = 16 fragments
    std::vector<File> files;
    files.reserve(16);
    bool saw_no_space = false;
    for (uint32_t i = 0; i < 64; ++i) {
        File file = fs.createFile();
        AppendResult result = fs.appendFragments(file, 1);
        if (!result.ok()) {
            CHECK_EQ(result.outcome, AppendOutcome::NoSpace);
            saw_no_space = true;
            break;
        }
        files.push_back(std::move(file));
    }
    CHECK(saw_no_space);
    CHECK_EQ(fs.freeFragments(), 0u);
    CHECK(fs.verifyInvariants());

    for (File& file : files) {
        fs.releaseFile(file);
    }
    CHECK(fs.verifyEmpty());
}

// 8) Deterministic mixed workload across many allocate/release rounds: every
// full release must restore bitmaps and the 1..7 histogram to zero.
void testRandomizedReleaseZeroLeak() {
    std::printf("--- randomized mixed workload / zero leak ---\n");
    Config config = makeConfig(8, 64);  // 512 blocks = 4096 fragments
    FfsCore fs(config);
    std::mt19937 rng(20261206u);

    for (uint32_t round = 0; round < 24; ++round) {
        std::vector<File> files;
        files.reserve(16);
        for (uint32_t i = 0; i < 16; ++i) {
            File file = fs.createFile();
            const uint32_t initial = static_cast<uint32_t>(1u + rng() % 7u);
            AppendResult r0 = fs.appendFragments(file, initial);
            CHECK(r0.ok());

            const uint32_t steps = static_cast<uint32_t>(rng() % 5u);
            for (uint32_t step = 0; step < steps; ++step) {
                const uint32_t grow = static_cast<uint32_t>(1u + rng() % 6u);
                AppendResult rg = fs.appendFragments(file, grow);
                CHECK(rg.ok());
            }
            if (rng() % 2u == 0u) {
                CHECK(fs.attachIndirectBlock(file) != kInvalidId);
            }
            if (rng() % 3u == 0u) {
                const uint32_t cluster_blocks =
                    static_cast<uint32_t>(1u + rng() % 3u);
                Extent extent = fs.allocateCluster(file, cluster_blocks);
                CHECK(extent.valid());
            }
            files.push_back(std::move(file));
            CHECK(fs.verifyInvariants());
        }

        for (File& file : files) {
            fs.releaseFile(file);
        }
        std::string error;
        if (!fs.verifyEmpty(&error)) {
            std::printf("  round %u leak: %s\n", round, error.c_str());
            ++g_failures;
        }
        ++g_checks;
    }

    // Invalid geometry must be rejected.
    bool threw = false;
    try {
        FfsCore bad(makeConfig(0, 8));
        (void)bad;
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

// 9) A failed multi-part append (whole block + fragment remainder that cannot
// be satisfied) must roll the whole-block commit back; discarding the File
// afterwards must not leak anything.
void testFailedAppendRollback() {
    std::printf("--- failed append rollback ---\n");
    FfsCore fs(makeConfig(1, 4));  // 4 blocks = 32 fragments
    std::vector<File> setup;
    setup.reserve(3);

    File whole_owner = fs.createFile();
    AppendResult r0 = fs.appendFragments(whole_owner, 8);  // one whole block 0
    CHECK(r0.ok());
    CHECK_EQ(r0.outcome, AppendOutcome::WholeBlocks);
    setup.push_back(std::move(whole_owner));

    File partial1 = fs.createFile();
    CHECK(fs.appendFragments(partial1, 7).ok());  // block1 [0,7), run len 1 left
    setup.push_back(std::move(partial1));
    File partial2 = fs.createFile();
    CHECK(fs.appendFragments(partial2, 7).ok());  // block2 [0,7), run len 1 left
    setup.push_back(std::move(partial2));

    // Only block 3 is wholly free; free space is 2 one-fragment runs + 8 frags.
    CHECK_EQ(fs.freeBlocks(), 1u);
    CHECK_EQ(fs.freeFragments(), 10u);
    CHECK_EQ(fs.cg(0).histogram()[1], 2u);
    CHECK(fs.verifyInvariants());

    File doomed = fs.createFile();
    AppendResult r = fs.appendFragments(doomed, 13);  // 1 whole + 5-frag tail
    CHECK(!r.ok());
    CHECK_EQ(r.outcome, AppendOutcome::NoSpace);

    // Rollback restored the exact pre-call maps/histogram.
    CHECK_EQ(fs.freeBlocks(), 1u);
    CHECK_EQ(fs.freeFragments(), 10u);
    CHECK_EQ(fs.cg(0).histogram()[1], 2u);
    CHECK(doomed.extents.empty());
    CHECK(!doomed.tail.valid());
    CHECK(fs.verifyInvariants());

    // `doomed` is intentionally dropped without releaseFile(); no leak.
    for (File& file : setup) {
        fs.releaseFile(file);
    }
    CHECK(fs.verifyEmpty());
}

}  // namespace

int main() {
    struct TestCase {
        const char* name;
        void (*function)();
    };
    const TestCase cases[] = {
        {"bitmap/histogram engine", testBitmapHistogramEngine},
        {"in-place extension and upgrade", testInPlaceExtensionAndUpgrade},
        {"cross-block boundary growth", testCrossBlockBoundaryGrowth},
        {"relocation migration and upgrade", testRelocationMigrationAndUpgrade},
        {"automatic policy switching", testPolicyAutoSwitch},
        {"policy selection strategies", testPolicySelectionStrategies},
        {"contiguous cluster allocation", testClusterAllocation},
        {"indirect block whole-block rule", testIndirectBlockForcesWholeBlock},
        {"allocation exhaustion", testExhaustion},
        {"failed append rollback", testFailedAppendRollback},
        {"randomized release zero-leak", testRandomizedReleaseZeroLeak},
    };

    for (const TestCase& test_case : cases) {
        std::printf("[RUN ] %s\n", test_case.name);
        test_case.function();
        std::printf("[DONE] %s (cumulative checks=%d failures=%d)\n\n", test_case.name,
                    g_checks, g_failures);
    }

    std::printf("========================================\n");
    std::printf("TOTAL: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
