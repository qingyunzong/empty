#include "bcfs/extent_fs.h"

#include <stdexcept>

namespace bcfs {

ExtentFs::ExtentFs(std::unique_ptr<INodeStore> store,
                   std::unique_ptr<IDevice> journal_device)
    : store_(std::move(store)),
      device_(std::move(journal_device)),
      journal_(std::make_unique<RingJournal>(device_.get())),
      tree_(std::make_unique<BTree>(store_.get())) {}

void ExtentFs::write_extent(uint64_t inode, uint32_t snapshot, uint64_t lo,
                            uint64_t hi, uint64_t phys_addr,
                            uint64_t phys_len) {
    // WAL-first: prepare the full truncation/merge transaction, persist it,
    // and only then mutate the B-Tree under the same journal sequence.
    MutationBatch batch = tree_->prepare_interval_write(
        inode, snapshot, lo, hi, BKeyFlags::kData, phys_addr, phys_len);
    uint64_t seq = journal_->append(batch, durable_seq_);
    tree_->apply(seq, batch);
}

void ExtentFs::punch_hole(uint64_t inode, uint32_t snapshot, uint64_t lo,
                          uint64_t hi) {
    MutationBatch batch = tree_->prepare_interval_write(
        inode, snapshot, lo, hi, BKeyFlags::kWhiteout, 0, 0);
    uint64_t seq = journal_->append(batch, durable_seq_);
    tree_->apply(seq, batch);
}

void ExtentFs::checkpoint() {
    uint64_t target = live_seq();
    tree_->flush(target);
    durable_seq_ = target;
}

RecoveryReport recover(INodeStore& store, const RingJournal& journal) {
    RecoveryReport report;
    report.scan = journal.scan();
    // If even the root image was lost, start from an empty tree and let the
    // full journal stream reconstruct every node.
    std::unique_ptr<BTree> holder =
        store.root_id() == 0 ? std::make_unique<BTree>(&store)
                             : std::make_unique<BTree>(&store,
                                                        store.root_id());
    BTree& tree = *holder;
    for (const JournalEntry& entry : report.scan.entries) {
        // Node watermarks and key-level guards make this replay idempotent.
        ApplyStats stats = tree.apply(entry.journal_seq, entry.mutations);
        report.replay.mutations_applied += stats.mutations_applied;
        report.replay.mutations_skipped_newer +=
            stats.mutations_skipped_newer;
        report.replay.mutations_skipped_watermark +=
            stats.mutations_skipped_watermark;
        report.recovered_to_seq = entry.journal_seq;
    }
    tree.flush(report.recovered_to_seq);
    return report;
}

}  // namespace bcfs
