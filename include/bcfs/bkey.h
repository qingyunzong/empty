// Unified variable-length style key used by the embedded bcachefs-like
// interval B-Tree.  A bkey is ordered by its *end* offset rather than its
// start offset, which makes the forward-scan truncation algorithm possible.
#ifndef BCFS_BKEY_H
#define BCFS_BKEY_H

#include <cstdint>
#include <vector>

namespace bcfs {

// Snapshot id used for the live (head) tree.
inline constexpr uint32_t kSnapshotLive = 0xffffffffu;

// Logical key tuple: (inode, offset_end, snapshot).
// Ordered lexicographically; extents are found through their end point.
struct Key {
    uint64_t inode = 0;
    uint64_t offset_end = 0;
    uint32_t snapshot = 0;

    constexpr bool operator<(const Key& other) const noexcept {
        if (inode != other.inode) return inode < other.inode;
        if (offset_end != other.offset_end) return offset_end < other.offset_end;
        return snapshot < other.snapshot;
    }
    constexpr bool operator==(const Key& other) const noexcept {
        return inode == other.inode && offset_end == other.offset_end &&
               snapshot == other.snapshot;
    }
    constexpr bool operator!=(const Key& other) const noexcept {
        return !(*this == other);
    }
    constexpr bool operator<=(const Key& other) const noexcept {
        return !(other < *this);
    }
};

enum class BKeyFlags : uint8_t {
    kData = 0,
    kWhiteout = 1,
};

// One extent record.  The covered logical interval is
// [offset_start, key.offset_end) inside (key.inode, key.snapshot).
struct BKey {
    Key key{};
    uint64_t offset_start = 0;
    uint64_t phys_addr = 0;  // backing physical block (data extents only)
    uint64_t phys_len = 0;   // physical extent length in blocks
    BKeyFlags flags = BKeyFlags::kData;
    uint64_t journal_seq = 0;  // version of the last mutating journal entry

    [[nodiscard]] bool is_whiteout() const noexcept {
        return flags == BKeyFlags::kWhiteout;
    }
    [[nodiscard]] uint64_t logical_len() const noexcept {
        return key.offset_end - offset_start;
    }
    [[nodiscard]] bool operator==(const BKey& other) const noexcept {
        return key == other.key && offset_start == other.offset_start &&
               phys_addr == other.phys_addr && phys_len == other.phys_len &&
               flags == other.flags && journal_seq == other.journal_seq;
    }
};

// Journal payload record.  A journal entry packs one or more mutations that
// together form a single transaction (e.g. one logical extent write).
struct Mutation {
    enum class Kind : uint8_t {
        kUpsert = 1,
        kDelete = 2,
    };
    Kind kind = Kind::kUpsert;
    BKey bkey{};
};

using MutationBatch = std::vector<Mutation>;

}  // namespace bcfs

#endif  // BCFS_BKEY_H
