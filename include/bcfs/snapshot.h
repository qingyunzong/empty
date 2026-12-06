// Snapshot hierarchy visibility reads.  Each snapshot has one parent
// (kSnapshotLive / UINT32_MAX denotes the live head, whose parent id 0 means
// "no further generation").  A logical read resolves a [lo, hi) interval by
// walking the ancestor chain from the requested snapshot toward the root and
// filling still-uncovered logical positions from the first generation that
// owns them, while honoring WHITEOUT tombstones as hard barriers.
#ifndef BCFS_SNAPSHOT_H
#define BCFS_SNAPSHOT_H

#include <cstdint>
#include <vector>

#include "bcfs/bkey.h"
#include "bcfs/btree.h"

namespace bcfs {

struct SnapshotInfo {
    uint32_t id = 0;
    uint32_t parent = 0;  // 0 == no parent (oldest generation)
};

struct DataSlice {
    uint64_t lo = 0;
    uint64_t hi = 0;
    uint32_t source_snapshot = 0;
    uint64_t phys_addr = 0;  // valid only when !is_hole
    bool is_hole = false;    // explicit WHITEOUT or no data in any ancestor
};

class SnapshotResolver {
public:
    SnapshotResolver(const BTree& tree,
                     std::vector<SnapshotInfo> snapshot_table);

    // Ancestor chain from `snapshot` toward the root, including itself.
    [[nodiscard]] std::vector<uint32_t> ancestry_chain(
        uint32_t snapshot) const;

    // Resolve [lo, hi) of one inode into generation-attributed data slices.
    [[nodiscard]] std::vector<DataSlice> read_range(uint64_t inode,
                                                    uint32_t snapshot,
                                                    uint64_t lo,
                                                    uint64_t hi) const;

private:
    const BTree& tree_;
    std::vector<SnapshotInfo> table_;
};

}  // namespace bcfs

#endif  // BCFS_SNAPSHOT_H
