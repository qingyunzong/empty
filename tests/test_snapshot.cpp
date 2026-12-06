#include "bcfs/node_store.h"
#include "bcfs/snapshot.h"

#include "test_framework.h"

using namespace bcfs;

namespace {

void expect_slice(const DataSlice& s, uint64_t lo, uint64_t hi,
                  uint32_t gen, bool hole) {
    CHECK_EQ(s.lo, lo);
    CHECK_EQ(s.hi, hi);
    CHECK_EQ(s.source_snapshot, gen);
    CHECK_EQ(s.is_hole, hole);
}

}  // namespace

TEST_CASE(snapshot_ancestry_chain_order) {
    NodeStore store;
    BTree tree(&store);
    std::vector<SnapshotInfo> table = {
        SnapshotInfo{1, 0}, SnapshotInfo{2, 1}, SnapshotInfo{3, 2}};
    SnapshotResolver resolver(tree, table);

    std::vector<uint32_t> chain = resolver.ancestry_chain(3);
    CHECK(chain == (std::vector<uint32_t>{3, 2, 1}));
    CHECK(resolver.ancestry_chain(1) == (std::vector<uint32_t>{1}));
}

TEST_CASE(snapshot_read_stitches_generations) {
    NodeStore store;
    BTree tree(&store);
    // Snapshot 1 (oldest) owns [0,100) at phys 1000.
    tree.insert_extent(1, 5, 1, 0, 100, 1000, 100);
    // Snapshot 2 overwrites only [40,60).
    tree.insert_extent(2, 5, 2, 40, 60, 2000, 20);
    // Snapshot 3 overwrites [70,80).
    tree.insert_extent(3, 5, 3, 70, 80, 3000, 10);

    std::vector<SnapshotInfo> table = {
        SnapshotInfo{1, 0}, SnapshotInfo{2, 1}, SnapshotInfo{3, 2}};
    SnapshotResolver resolver(tree, table);

    std::vector<DataSlice> slices = resolver.read_range(5, 3, 0, 100);
    // [0,40) gen1, [40,60) gen2, [60,70) gen1, [70,80) gen3, [80,100) gen1
    CHECK_EQ(slices.size(), 5u);
    expect_slice(slices[0], 0, 40, 1, false);
    expect_slice(slices[1], 40, 60, 2, false);
    expect_slice(slices[2], 60, 70, 1, false);
    expect_slice(slices[3], 70, 80, 3, false);
    expect_slice(slices[4], 80, 100, 1, false);
    CHECK_EQ(slices[1].phys_addr, 2000u);
    // Physical attribution must account for the sub-range offset.
    std::vector<DataSlice> sub = resolver.read_range(5, 2, 45, 55);
    CHECK_EQ(sub.size(), 1u);
    CHECK_EQ(sub.front().phys_addr, 2005u);
}

TEST_CASE(snapshot_whiteout_masks_ancestors) {
    NodeStore store;
    BTree tree(&store);
    tree.insert_extent(1, 6, 1, 0, 100, 4000, 100);
    // Child snapshot punches [20,40): ancestors must become invisible there.
    tree.punch_whiteout(2, 6, 2, 20, 40);

    std::vector<SnapshotInfo> table = {SnapshotInfo{1, 0},
                                       SnapshotInfo{2, 1}};
    SnapshotResolver resolver(tree, table);
    std::vector<DataSlice> slices = resolver.read_range(6, 2, 0, 100);
    CHECK_EQ(slices.size(), 3u);
    expect_slice(slices[0], 0, 20, 1, false);
    expect_slice(slices[1], 20, 40, 2, true);
    expect_slice(slices[2], 40, 100, 1, false);

    // Reading at the older generation never sees the child tombstone.
    std::vector<DataSlice> old = resolver.read_range(6, 1, 0, 100);
    CHECK_EQ(old.size(), 1u);
    CHECK(!old.front().is_hole);
}

TEST_CASE(snapshot_same_offset_multigeneration_hole_and_overwrite) {
    NodeStore store;
    BTree tree(&store);
    // Same logical offset rewritten and punched across three generations.
    tree.insert_extent(1, 9, 1, 0, 10, 100, 10);
    tree.punch_whiteout(2, 9, 2, 0, 10);
    tree.insert_extent(3, 9, 3, 0, 10, 500, 10);

    std::vector<SnapshotInfo> table = {SnapshotInfo{1, 0},
                                       SnapshotInfo{2, 1},
                                       SnapshotInfo{3, 2}};
    SnapshotResolver resolver(tree, table);

    std::vector<DataSlice> at3 = resolver.read_range(9, 3, 0, 10);
    CHECK_EQ(at3.size(), 1u);
    expect_slice(at3[0], 0, 10, 3, false);

    std::vector<DataSlice> at2 = resolver.read_range(9, 2, 0, 10);
    CHECK_EQ(at2.size(), 1u);
    expect_slice(at2[0], 0, 10, 2, true);

    std::vector<DataSlice> at1 = resolver.read_range(9, 1, 0, 10);
    CHECK_EQ(at1.size(), 1u);
    expect_slice(at1[0], 0, 10, 1, false);
}

TEST_CASE(snapshot_sparse_region_reports_hole) {
    NodeStore store;
    BTree tree(&store);
    tree.insert_extent(1, 11, 1, 0, 10, 1, 10);
    std::vector<SnapshotInfo> table = {SnapshotInfo{1, 0}};
    SnapshotResolver resolver(tree, table);
    std::vector<DataSlice> slices = resolver.read_range(11, 1, 0, 30);
    CHECK_EQ(slices.size(), 2u);
    expect_slice(slices[0], 0, 10, 1, false);
    expect_slice(slices[1], 10, 30, 0, true);
}
