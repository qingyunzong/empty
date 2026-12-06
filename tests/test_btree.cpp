#include <algorithm>
#include <vector>

#include "bcfs/btree.h"
#include "bcfs/node_store.h"

#include "test_framework.h"

using namespace bcfs;

namespace {

[[nodiscard]] BKey find_extent(const std::vector<BKey>& all, uint64_t inode,
                               uint32_t snap, uint64_t end) {
    for (const BKey& b : all) {
        if (b.key.inode == inode && b.key.snapshot == snap &&
            b.key.offset_end == end) {
            return b;
        }
    }
    throw std::runtime_error("extent not found");
}

[[nodiscard]] bool has_extent(const std::vector<BKey>& all, uint64_t inode,
                              uint32_t snap, uint64_t end) {
    return std::any_of(all.begin(), all.end(), [&](const BKey& b) {
        return b.key.inode == inode && b.key.snapshot == snap &&
               b.key.offset_end == end;
    });
}

}  // namespace

TEST_CASE(btree_five_overwrite_cases) {
    NodeStore store;
    BTree tree(&store);
    constexpr uint32_t snap = kSnapshotLive;

    // Base extent [100, 200) -> phys 1000..
    tree.insert_extent(1, 7, snap, 100, 200, 1000, 100);

    // Case 1: full overwrite of a smaller extent written first.
    tree.insert_extent(2, 7, snap, 300, 320, 2000, 20);
    tree.insert_extent(3, 7, snap, 300, 320, 2100, 20);
    BKey overwritten = find_extent(tree.enumerate(7, snap), 7, snap, 320);
    CHECK_EQ(overwritten.phys_addr, 2100u);

    // Case 2: trim the right end of [100,200) with [150,180):
    // survivors [100,150) and new [150,180), old right piece [180,200).
    tree.insert_extent(4, 7, snap, 150, 180, 3000, 30);
    std::vector<BKey> all = tree.enumerate(7, snap);
    BKey left = find_extent(all, 7, snap, 150);
    CHECK_EQ(left.offset_start, 100u);
    CHECK_EQ(left.phys_addr, 1000u);
    BKey right_piece = find_extent(all, 7, snap, 200);
    CHECK_EQ(right_piece.offset_start, 180u);
    CHECK_EQ(right_piece.phys_addr, 1080u);

    // Case 3: trim the left end: overwrite [100,120).
    tree.insert_extent(5, 7, snap, 100, 120, 4000, 20);
    all = tree.enumerate(7, snap);
    BKey trimmed = find_extent(all, 7, snap, 150);
    CHECK_EQ(trimmed.offset_start, 120u);
    CHECK_EQ(trimmed.phys_addr, 1020u);

    // Case 4: middle split of [180,200) via [185,195).
    tree.insert_extent(6, 7, snap, 185, 195, 5000, 10);
    all = tree.enumerate(7, snap);
    BKey split_l = find_extent(all, 7, snap, 185);
    BKey split_r = find_extent(all, 7, snap, 200);
    CHECK_EQ(split_l.offset_start, 180u);
    CHECK_EQ(split_l.phys_addr, 1080u);
    CHECK_EQ(split_r.offset_start, 195u);
    CHECK_EQ(split_r.phys_addr, 1095u);

    // Case 5: WHITEOUT punch across multiple extents [140, 210).
    tree.punch_whiteout(7, 7, snap, 140, 210);
    all = tree.enumerate(7, snap);
    BKey hole = find_extent(all, 7, snap, 210);
    CHECK(hole.is_whiteout());
    CHECK_EQ(hole.offset_start, 140u);

    // Non-overlapping inode stays untouched.
    tree.insert_extent(8, 8, snap, 0, 50, 9000, 50);
    CHECK(has_extent(tree.enumerate(8, snap), 8, snap, 50));
}

TEST_CASE(btree_adjacent_auto_merge) {
    NodeStore store;
    BTree tree(&store);
    constexpr uint32_t snap = kSnapshotLive;

    // Two writes with contiguous physical addresses become one extent.
    tree.insert_extent(1, 9, snap, 0, 10, 500, 10);
    tree.insert_extent(2, 9, snap, 10, 20, 510, 10);
    std::vector<BKey> all = tree.enumerate(9, snap);
    CHECK_EQ(all.size(), 1u);
    CHECK_EQ(all.front().offset_start, 0u);
    CHECK_EQ(all.front().key.offset_end, 20u);
    CHECK_EQ(all.front().phys_addr, 500u);
    CHECK_EQ(all.front().phys_len, 20u);

    // Non-contiguous physical addresses must not merge.
    tree.insert_extent(3, 9, snap, 20, 30, 700, 10);
    all = tree.enumerate(9, snap);
    CHECK_EQ(all.size(), 2u);

    // Adjacent whiteouts always coalesce regardless of physical layout.
    tree.punch_whiteout(4, 9, snap, 40, 50);
    tree.punch_whiteout(5, 9, snap, 50, 60);
    all = tree.enumerate(9, snap);
    BKey merged_hole = find_extent(all, 9, snap, 60);
    CHECK(merged_hole.is_whiteout());
    CHECK_EQ(merged_hole.offset_start, 40u);
}

TEST_CASE(btree_node_splits_and_watermarks) {
    NodeStore store;
    BTree tree(&store);
    constexpr uint32_t snap = kSnapshotLive;

    // Force many leaf splits with disjoint extents.
    for (uint64_t i = 1; i <= 200; ++i) {
        tree.insert_extent(i, 1, snap, i * 10, i * 10 + 5,
                           10000 + i * 100, 5);
    }
    CHECK(tree.node_count() > 3);
    std::vector<BKey> all = tree.enumerate(1, snap);
    CHECK_EQ(all.size(), 200u);

    // Every node watermark reflects the last absorbed journal sequence.
    uint64_t root_mark = tree.node_watermark(tree.root_id());
    CHECK_EQ(root_mark, 200u);

    tree.flush(200);
    BTree reopened(&store, store.root_id());
    CHECK_EQ(reopened.enumerate(1, snap).size(), 200u);
    CHECK_EQ(reopened.node_watermark(reopened.root_id()), 200u);
}

TEST_CASE(btree_snapshot_isolation) {
    NodeStore store;
    BTree tree(&store);

    tree.insert_extent(1, 1, 10, 0, 100, 700, 100);
    tree.insert_extent(2, 1, 20, 0, 100, 900, 100);
    std::vector<BKey> gen10 = tree.enumerate(1, 10);
    std::vector<BKey> gen20 = tree.enumerate(1, 20);
    CHECK_EQ(gen10.size(), 1u);
    CHECK_EQ(gen20.size(), 1u);
    CHECK_EQ(gen10.front().phys_addr, 700u);
    CHECK_EQ(gen20.front().phys_addr, 900u);
}
