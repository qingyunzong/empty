// Embeddable facade tying together the interval B-Tree, the circular journal
// and the node image store, plus the crash-recovery replay driver.
#ifndef BCFS_EXTENT_FS_H
#define BCFS_EXTENT_FS_H

#include <memory>

#include "bcfs/btree.h"
#include "bcfs/journal.h"
#include "bcfs/node_store.h"
#include "bcfs/snapshot.h"

namespace bcfs {

class ExtentFs {
public:
    ExtentFs(std::unique_ptr<INodeStore> store,
             std::unique_ptr<IDevice> journal_device);

    BTree& tree() noexcept { return *tree_; }
    RingJournal& journal() noexcept { return *journal_; }
    INodeStore& store() noexcept { return *store_; }

    void write_extent(uint64_t inode, uint32_t snapshot, uint64_t lo,
                      uint64_t hi, uint64_t phys_addr, uint64_t phys_len);
    void punch_hole(uint64_t inode, uint32_t snapshot, uint64_t lo,
                    uint64_t hi);

    // Checkpoint: flush every node image and advance the durable watermark so
    // older journal entries become reclaimable on the next wrap.
    void checkpoint();

    [[nodiscard]] uint64_t durable_seq() const noexcept {
        return durable_seq_;
    }
    [[nodiscard]] uint64_t live_seq() const noexcept {
        return journal_->next_seq() - 1;
    }

private:
    std::unique_ptr<INodeStore> store_;
    std::unique_ptr<IDevice> device_;
    std::unique_ptr<RingJournal> journal_;
    std::unique_ptr<BTree> tree_;
    uint64_t durable_seq_ = 0;
};

struct RecoveryReport {
    JournalScan scan;
    ApplyStats replay;
    uint64_t recovered_to_seq = 0;
};

// Rebuild a tree from the persistent node images and replay every journal
// entry whose sequence is above the per-node `last_journal_seq` watermark.
// Replaying the same stream twice is provably idempotent: node watermarks
// short-circuit whole entries and key-level seq guards reject stale versions.
[[nodiscard]] RecoveryReport recover(INodeStore& store,
                                     const RingJournal& journal);

}  // namespace bcfs

#endif  // BCFS_EXTENT_FS_H
