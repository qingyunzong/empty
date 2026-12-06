#include <algorithm>
#include <random>

#include "bcfs/extent_fs.h"

#include "test_framework.h"

using namespace bcfs;

// A deliberately small journal ring forces many wraps while the workload
// runs far longer than the ring's entry capacity.  Recovery must still
// converge on the live state using whatever surviving suffix plus the
// checkpointed node images remains.
TEST_CASE(recovery_small_ring_many_wraps) {
    auto store = std::make_unique<NodeStore>();
    auto device = std::make_unique<MemoryDevice>(2048);
    NodeStore* store_raw = store.get();
    MemoryDevice* device_raw = device.get();
    ExtentFs fs(std::move(store), std::move(device));

    std::mt19937_64 rng(7);
    for (int i = 0; i < 300; ++i) {
        uint64_t lo = rng() % 200;
        uint64_t hi = lo + 1 + (rng() % 20);
        fs.write_extent(1 + rng() % 2, kSnapshotLive, lo, hi,
                        9000 + static_cast<uint64_t>(i) * 31u, hi - lo);
        if (i % 25 == 24) fs.checkpoint();
    }
    fs.checkpoint();
    std::vector<BKey> expected = fs.tree().enumerate_all();
    std::sort(expected.begin(), expected.end(),
              [](const BKey& a, const BKey& b) { return a.key < b.key; });

    RingJournal journal(device_raw);
    RecoveryReport report = recover(*store_raw, journal);
    CHECK_EQ(report.recovered_to_seq, fs.live_seq());
    BTree recovered(store_raw, store_raw->root_id());
    std::vector<BKey> actual = recovered.enumerate_all();
    std::sort(actual.begin(), actual.end(),
              [](const BKey& a, const BKey& b) { return a.key < b.key; });
    CHECK(actual == expected);
}
