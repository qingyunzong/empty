#include <cstring>

#include "bcfs/journal.h"

#include "test_framework.h"

using namespace bcfs;

namespace {

[[nodiscard]] MutationBatch sample_batch(std::size_t n) {
    MutationBatch batch;
    for (std::size_t i = 0; i < n; ++i) {
        Mutation mut;
        mut.kind = Mutation::Kind::kUpsert;
        mut.bkey.key = Key{42, 100 + i, kSnapshotLive};
        mut.bkey.offset_start = i;
        mut.bkey.phys_addr = 500 + i;
        mut.bkey.phys_len = 1;
        batch.push_back(mut);
    }
    return batch;
}

}  // namespace

TEST_CASE(journal_packed_entries_and_roundtrip) {
    MemoryDevice device(4096);
    RingJournal journal(&device);

    uint64_t s1 = journal.append(sample_batch(5), 0);
    uint64_t s2 = journal.append(sample_batch(3), s1);
    CHECK_EQ(s1, 1u);
    CHECK_EQ(s2, 2u);

    JournalScan scan = journal.scan();
    CHECK_EQ(scan.entries.size(), 2u);
    CHECK_EQ(scan.oldest_seq, 1u);
    CHECK_EQ(scan.newest_seq, 2u);
    CHECK_EQ(scan.entries[0].mutations.size(), 5u);
    CHECK_EQ(scan.entries[1].mutations.size(), 3u);
    CHECK_EQ(scan.entries[0].journal_seq, 1u);
    CHECK_EQ(scan.entries[1].prev_seq, 1u);
}

TEST_CASE(journal_torn_tail_truncation) {
    MemoryDevice device(4096);
    RingJournal journal(&device);
    journal.append(sample_batch(4), 0);
    journal.append(sample_batch(4), 1);
    uint64_t third = journal.append(sample_batch(4), 2);
    CHECK_EQ(third, 3u);

    // Simulate a crash in the middle of the third entry's write.
    device.simulate_torn_tail();
    JournalScan scan = journal.scan();
    CHECK(scan.torn_records >= 1);
    CHECK_EQ(scan.entries.size(), 2u);
    CHECK_EQ(scan.newest_seq, 2u);
}

TEST_CASE(journal_wraparound_reclaims_stale_entries) {
    MemoryDevice device(1024);
    RingJournal journal(&device);

    uint64_t last = 0;
    for (int i = 0; i < 25; ++i) {
        last = journal.append(sample_batch(4), last);
    }
    CHECK_EQ(last, 25u);
    JournalScan scan = journal.scan();
    CHECK(!scan.entries.empty());
    // The chain must be contiguous and only hold surviving recent entries.
    uint64_t expect_prev = 0;
    for (const JournalEntry& e : scan.entries) {
        if (expect_prev != 0) CHECK_EQ(e.prev_seq, expect_prev);
        expect_prev = e.journal_seq;
    }
    CHECK_EQ(scan.newest_seq, 25u);
    CHECK(scan.stale_records >= 1 || scan.entries.size() < 25);
}

TEST_CASE(journal_crc_catches_corruption) {
    MemoryDevice device(4096);
    RingJournal journal(&device);
    journal.append(sample_batch(2), 0);

    // Flip a payload byte directly on the device.
    char flip = 0;
    device.read(24, &flip, 1);
    flip = static_cast<char>(static_cast<uint8_t>(flip) ^ 0xffu);
    device.write(24, &flip, 1);

    JournalScan scan = journal.scan();
    CHECK(scan.torn_records >= 1);
    CHECK(scan.entries.empty());
}

TEST_CASE(journal_payload_codec) {
    MutationBatch batch = sample_batch(6);
    batch.push_back(Mutation{Mutation::Kind::kDelete, BKey{}});
    std::string encoded = RingJournal::encode_payload(batch);
    MutationBatch decoded;
    CHECK(RingJournal::decode_payload(encoded, decoded));
    CHECK_EQ(decoded.size(), batch.size());
    CHECK(decoded.back().kind == Mutation::Kind::kDelete);
    CHECK(decoded.front().bkey.key.offset_end == 100u);

    std::string garbage = encoded;
    garbage.push_back(static_cast<char>(7));
    MutationBatch bad;
    CHECK(!RingJournal::decode_payload(garbage, bad));
}
