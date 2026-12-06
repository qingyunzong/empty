// Interval B-Tree (B+Tree) keyed by the end-position tuple
// (inode, offset_end, snapshot).  Leaf nodes form a forward linked list so an
// extent insertion can locate the first candidate with one lower_bound and
// then perform a single forward scan across every overlapping extent.
//
// Every node remembers the highest journal sequence it has absorbed in
// `last_journal_seq` (the bcachefs-style per-node watermark).  The topology is
// append-only (nodes only split, never merge) which makes crash recovery
// through journal replay straightforward.
#ifndef BCFS_BTREE_H
#define BCFS_BTREE_H

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "bcfs/bkey.h"

namespace bcfs {

struct NodeImage {
    uint64_t id = 0;
    bool is_leaf = true;
    uint64_t next_leaf = 0;  // leaf chain pointer, 0 == end of chain
    uint64_t last_journal_seq = 0;
    std::vector<BKey> entries;            // leaf payload
    std::vector<struct ChildRef> children;  // internal payload
};

struct ChildRef {
    uint64_t id = 0;
    bool is_leaf = true;
    Key sep{};  // smallest key routed to this child (Key{} for the leftmost)
};

// Persistent image store.  Images are self-describing and CRC protected so a
// torn node image can be detected during recovery.
class INodeStore {
public:
    virtual ~INodeStore() = default;
    [[nodiscard]] virtual bool load(uint64_t id, NodeImage& out) const = 0;
    virtual void store(const NodeImage& image) = 0;
    [[nodiscard]] virtual uint64_t root_id() const = 0;
    virtual void set_root(uint64_t id) = 0;
    [[nodiscard]] virtual uint64_t highest_id() const = 0;
};

struct ApplyStats {
    uint64_t mutations_applied = 0;
    uint64_t mutations_skipped_newer = 0;   // key-level version guard
    uint64_t mutations_skipped_watermark = 0;  // node watermark guard
};

class BTree {
public:
    // Fresh empty tree backed by `store`.
    explicit BTree(INodeStore* store);
    // Tree loaded from an existing root (used during crash recovery).
    BTree(INodeStore* store, uint64_t root_id);
    ~BTree();

    BTree(const BTree&) = delete;
    BTree& operator=(const BTree&) = delete;

    // Apply one packed journal transaction.  Every mutation belongs to the
    // same monotonically increasing `journal_seq`.  Safe to call during
    // recovery replay: mutations at or below a node watermark are filtered and
    // keys carrying a newer journal_seq are never overwritten.
    ApplyStats apply(uint64_t journal_seq, const MutationBatch& batch);

    // High level extent operations; they build the truncation mutation batch
    // (the five overwrite cases) and apply it atomically.
    ApplyStats insert_extent(uint64_t journal_seq, uint64_t inode,
                             uint32_t snapshot, uint64_t lo, uint64_t hi,
                             uint64_t phys_addr, uint64_t phys_len);
    ApplyStats punch_whiteout(uint64_t journal_seq, uint64_t inode,
                              uint32_t snapshot, uint64_t lo, uint64_t hi);

    // Enumerate all stored bkeys of one (inode, snapshot), ordered by end key.
    [[nodiscard]] std::vector<BKey> enumerate(uint64_t inode,
                                              uint32_t snapshot) const;
    [[nodiscard]] std::vector<BKey> enumerate_all() const;

    // Persist every dirty node together with its ancestor path and publish the
    // root.  After this call the tree image is consistent at
    // `durable_journal_seq`.
    void flush(uint64_t durable_journal_seq);

    [[nodiscard]] uint64_t root_id() const noexcept { return root_id_; }
    [[nodiscard]] uint64_t node_watermark(uint64_t id) const;
    [[nodiscard]] std::size_t node_count() const noexcept {
        return nodes_.size();
    }

    // Pure helper: turn one logical interval write into the truncation
    // mutation batch (the five overwrite cases).  Exposed so the WAL can
    // persist the exact transaction before it is applied to the tree.
    [[nodiscard]] static MutationBatch build_interval_mutations(
        const std::vector<BKey>& overlaps, uint64_t inode, uint32_t snapshot,
        uint64_t lo, uint64_t hi, BKeyFlags flags, uint64_t phys_addr,
        uint64_t phys_len);
    // Extend a truncation batch with adjacent-extent coalescing mutations.
    [[nodiscard]] static MutationBatch append_merges(
        MutationBatch batch, const std::vector<BKey>& neighborhood);
    // Compute the neighborhood as it will look after the truncation batch
    // (before coalescing), so merge mutations target post-truncation keys.
    [[nodiscard]] static std::vector<BKey> simulate_post_truncation(
        const std::vector<BKey>& overlaps, uint64_t inode, uint32_t snapshot,
        uint64_t lo, uint64_t hi, BKeyFlags flags, uint64_t phys_addr,
        uint64_t phys_len);
    // Build the complete transaction for one interval write, including
    // auto-merges, against the current tree contents.
    [[nodiscard]] MutationBatch prepare_interval_write(
        uint64_t inode, uint32_t snapshot, uint64_t lo, uint64_t hi,
        BKeyFlags flags, uint64_t phys_addr, uint64_t phys_len);

private:
    struct Node;

    INodeStore* store_;
    uint64_t root_id_ = 0;
    uint64_t next_id_ = 1;
    mutable std::unordered_map<uint64_t, std::unique_ptr<Node>> nodes_;
    std::unordered_map<uint64_t, uint64_t> parent_;

    void rebuild_parent_map();

    [[nodiscard]] Node* fresh_leaf();
    [[nodiscard]] Node* fresh_internal();
    [[nodiscard]] Node* get_node(uint64_t id) const;
    [[nodiscard]] Node* descend(const Key& key);
    void bump_path(uint64_t leaf_id, uint64_t journal_seq);
    void split_leaf(Node* node);
    void split_internal(Node* node);
    [[nodiscard]] std::vector<BKey> scan_neighborhood(uint64_t inode,
                                                      uint32_t snapshot,
                                                      uint64_t lo,
                                                      uint64_t hi) const;
};

}  // namespace bcfs

#endif  // BCFS_BTREE_H
