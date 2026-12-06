#include <algorithm>
#include <random>

#include "bcfs/extent_fs.h"
#include "bcfs/journal.h"
#include "bcfs/node_store.h"

#include "test_framework.h"

using namespace bcfs;

namespace {

[[nodiscard]] std::vector<BKey> sorted_all(const BTree& tree) {
    std::vector<BKey> all = tree.enumerate_all();
    std::sort(all.begin(), all.end(),
              [](const BKey& a, const BKey& b) { return a.key < b.key; });
    return all;
}

void run_random_workload(ExtentFs& fs, std::mt19937_64& rng, int ops) {
    std::uniform_int_distribution<uint64_t> inode_dist(1, 4);
    std::uniform_int_distribution<uint64_t> off_dist(0, 500);
    std::uniform_int_distribution<uint64_t> len_dist(1, 40);
    std::uniform_int_distribution<int> kind_dist(0, 3);
    for (int i = 0; i < ops; ++i) {
        uint64_t inode = inode_dist(rng);
        uint64_t lo = off_dist(rng);
        uint64_t len = len_dist(rng);
        uint64_t hi = lo + len;
        if (kind_dist(rng) == 0) {
            fs.punch_hole(inode, kSnapshotLive, lo, hi);
        } else {
            uint64_t phys = 10000 + (static_cast<uint64_t>(i) * 67u);
            fs.write_extent(inode, kSnapshotLive, lo, hi, phys, len);
        }
    }
}

}  // namespace

TEST_CASE(recovery_replays_unflushed_journal_after_crash) {
    auto store = std::make_unique<NodeStore>();
    auto device = std::make_unique<MemoryDevice>(8192);
    NodeStore* store_raw = store.get();
    MemoryDevice* device_raw = device.get();
    ExtentFs fs(std::move(store), std::move(device));

    std::mt19937_64 rng(1234);
    run_random_workload(fs, rng, 60);
    fs.checkpoint();
    run_random_workload(fs, rng, 40);  // journaled but never checkpointed

    std::vector<BKey> expected = sorted_all(fs.tree());
    uint64_t live_seq = fs.live_seq();

    // Crash: lose every node image written after the last checkpoint while
    // the journal ring survives intact.
    std::size_t lost = store_raw->simulate_crash(fs.durable_seq());
    CHECK(lost >= 1 || store_raw->image_count() >= 1);

    RingJournal replay_journal(device_raw);
    RecoveryReport report = recover(*store_raw, replay_journal);
    CHECK_EQ(report.recovered_to_seq, live_seq);
    CHECK(report.replay.mutations_applied > 0);

    BTree recovered(store_raw, store_raw->root_id());
    std::vector<BKey> actual = sorted_all(recovered);
    CHECK(actual == expected);
}

TEST_CASE(recovery_double_replay_is_idempotent) {
    auto store = std::make_unique<NodeStore>();
    auto device = std::make_unique<MemoryDevice>(8192);
    NodeStore* store_raw = store.get();
    MemoryDevice* device_raw = device.get();
    ExtentFs fs(std::move(store), std::move(device));

    std::mt19937_64 rng(99);
    run_random_workload(fs, rng, 50);
    fs.checkpoint();
    run_random_workload(fs, rng, 25);
    std::vector<BKey> expected = sorted_all(fs.tree());
    store_raw->simulate_crash(fs.durable_seq());

    RingJournal journal1(device_raw);
    RecoveryReport first = recover(*store_raw, journal1);
    CHECK(first.replay.mutations_applied > 0);

    // Replay the exact same stream against the now up-to-date node images.
    RingJournal journal2(device_raw);
    RecoveryReport second = recover(*store_raw, journal2);
    CHECK_EQ(second.replay.mutations_applied, 0u);
    CHECK(second.replay.mutations_skipped_watermark > 0);

    BTree recovered(store_raw, store_raw->root_id());
    CHECK(sorted_all(recovered) == expected);
}

TEST_CASE(recovery_partial_node_flush_random_points) {
    for (uint64_t seed = 1; seed <= 5; ++seed) {
        auto store = std::make_unique<NodeStore>();
        auto device = std::make_unique<MemoryDevice>(1 << 14);
        NodeStore* store_raw = store.get();
        MemoryDevice* device_raw = device.get();
        ExtentFs fs(std::move(store), std::move(device));

        std::mt19937_64 rng(seed);
        run_random_workload(fs, rng, 80);
        // Crash with a random subset of node images missing (partial flush
        // ordering; the root may be among the lost images).
        std::vector<BKey> expected = sorted_all(fs.tree());
        unsigned keep =
            std::uniform_int_distribution<unsigned>(20, 80)(rng);
        store_raw->drop_random_images(seed * 7919u, keep);

        RingJournal journal(device_raw);
        RecoveryReport report = recover(*store_raw, journal);
        CHECK_EQ(report.recovered_to_seq, fs.live_seq());
        BTree recovered(store_raw, store_raw->root_id());
        CHECK(sorted_all(recovered) == expected);
    }
}

TEST_CASE(recovery_torn_journal_tail_keeps_prefix) {
    auto store = std::make_unique<NodeStore>();
    auto device = std::make_unique<MemoryDevice>(8192);
    NodeStore* store_raw = store.get();
    MemoryDevice* device_raw = device.get();
    ExtentFs fs(std::move(store), std::move(device));

    fs.write_extent(1, kSnapshotLive, 0, 10, 100, 10);
    fs.write_extent(1, kSnapshotLive, 10, 20, 200, 10);
    fs.checkpoint();
    fs.write_extent(1, kSnapshotLive, 20, 30, 300, 10);
    uint64_t committed = fs.live_seq();

    device_raw->simulate_torn_tail();
    RingJournal journal(device_raw);
    RecoveryReport report = recover(*store_raw, journal);
    CHECK(report.scan.torn_records >= 1);
    CHECK_EQ(report.recovered_to_seq, committed - 1);

    BTree recovered(store_raw, store_raw->root_id());
    std::vector<BKey> all = recovered.enumerate(1, kSnapshotLive);
    // The torn third transaction must be absent; its extent ended at 30.
    bool has_30 = false;
    for (const BKey& b : all) has_30 = has_30 || b.key.offset_end == 30;
    CHECK(!has_30);
}

TEST_CASE(recovery_watermark_skips_durable_entries) {
    auto store = std::make_unique<NodeStore>();
    auto device = std::make_unique<MemoryDevice>(8192);
    NodeStore* store_raw = store.get();
    MemoryDevice* device_raw = device.get();
    ExtentFs fs(std::move(store), std::move(device));

    for (int i = 0; i < 10; ++i) {
        fs.write_extent(1, kSnapshotLive, static_cast<uint64_t>(i) * 4,
                        static_cast<uint64_t>(i) * 4 + 4,
                        5000 + static_cast<uint64_t>(i) * 4, 4);
    }
    fs.checkpoint();
    for (int i = 10; i < 15; ++i) {
        fs.write_extent(1, kSnapshotLive, static_cast<uint64_t>(i) * 4,
                        static_cast<uint64_t>(i) * 4 + 4,
                        5000 + static_cast<uint64_t>(i) * 4, 4);
    }
    std::vector<BKey> expected = sorted_all(fs.tree());

    RingJournal journal(device_raw);
    RecoveryReport report = recover(*store_raw, journal);
    // Entries <= the checkpoint watermark hit the per-node watermark guard.
    CHECK(report.replay.mutations_skipped_watermark > 0);
    BTree recovered(store_raw, store_raw->root_id());
    CHECK(sorted_all(recovered) == expected);
}
