#include <cstdint>
#include <cstring>
#include <vector>

#include "dm_integrity/checksum.hpp"

#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace dmi_test {

namespace {

struct RecordingApply {
    int calls = 0;
    std::vector<uint64_t> logical_lbas;
    std::vector<std::vector<uint8_t>> data_blobs;

    bool operator()(const dm_integrity::JournalEntry& entry) {
        ++calls;
        logical_lbas.push_back(entry.logical_sector);
        data_blobs.push_back(entry.data);
        return true;
    }
};

struct RingFixture {
    LayoutConfig config;
    LayoutGeometry geometry;
    std::shared_ptr<MemoryBlockDevice> device;
    std::unique_ptr<dm_integrity::JournalRing> ring;
    std::unique_ptr<ITagCalculator> tags;

    RingFixture(uint32_t tag_size = 4, uint64_t interleave = 8, uint32_t slots = 4,
                uint32_t max_batch = 1, uint64_t initial_commit = 1,
                uint64_t logical_sectors = 64) {
        config = make_config(tag_size, interleave, slots, max_batch);
        device = make_memory_device(config, logical_sectors);
        std::string error;
        if (!dm_integrity::build_layout_geometry(config, device->sector_count(), geometry,
                                                  error)) {
            std::fprintf(stderr, "fixture geometry error: %s\n", error.c_str());
        }
        tags = make_tags(tag_size);
        ring = std::make_unique<dm_integrity::JournalRing>(device, geometry, tag_size,
                                                            initial_commit);
    }
};

}  // namespace

static void test_segment_commit_and_scan_roundtrip() {
    section("journal: commit/scan round-trip and slot rotation");
    RingFixture fixture;
    auto& ring = *fixture.ring;
    auto& geo = fixture.geometry;

    std::vector<uint8_t> data0 = make_sector_pattern(512, 11);
    JournalEntry entry0 = make_entry(0, data0, *fixture.tags);
    dm_integrity::CommitOutcome outcome0 = ring.commit({entry0});
    DMI_CHECK(outcome0.ok);
    DMI_CHECK_EQ(outcome0.commit_id, 1u);
    DMI_CHECK_EQ(outcome0.slot, 1u);  // 1 % 4
    DMI_CHECK_EQ(outcome0.segment_length,
                 static_cast<uint32_t>(dm_integrity::kSegmentHeaderSize +
                                      dm_integrity::kEntryHeaderSize + 4u + 512u));

    std::vector<uint8_t> data1 = make_sector_pattern(512, 22);
    JournalEntry entry1 = make_entry(3, data1, *fixture.tags);
    dm_integrity::CommitOutcome outcome1 = ring.commit({entry1});
    DMI_CHECK(outcome1.ok);
    DMI_CHECK_EQ(outcome1.commit_id, 2u);
    DMI_CHECK_EQ(outcome1.slot, 2u);

    std::string error;
    DMI_CHECK(ring.mark_checkpointed(outcome0.slot, outcome0.commit_id, error));

    dm_integrity::RecoveryReport report = ring.scan();
    DMI_CHECK(report.ok);
    DMI_CHECK_EQ(report.valid_segments.size(), 2u);
    DMI_CHECK_EQ(report.invalid_slots.size(), 0u);

    const dm_integrity::SegmentInfo* seg_id1 = nullptr;
    const dm_integrity::SegmentInfo* seg_id2 = nullptr;
    for (const auto& segment : report.valid_segments) {
        if (segment.commit_id == 1u) seg_id1 = &segment;
        if (segment.commit_id == 2u) seg_id2 = &segment;
    }
    DMI_REQUIRE(seg_id1 != nullptr);
    DMI_REQUIRE(seg_id2 != nullptr);
    DMI_CHECK(seg_id1->checkpointed);
    DMI_CHECK(!seg_id2->checkpointed);
    DMI_CHECK_EQ(seg_id1->entries.size(), 1u);
    DMI_CHECK_EQ(seg_id1->entries[0].logical_sector, 0u);
    DMI_CHECK(seg_id1->entries[0].data == data0);
    DMI_CHECK(seg_id1->entries[0].tag == entry0.tag);
    DMI_CHECK(seg_id2->entries[0].data == data1);
    DMI_CHECK(seg_id2->entries[0].tag == entry1.tag);
    DMI_CHECK_EQ(geo.journal_slot_byte_offset(1), 512u + 1u * 2u * 512u);
}

static void test_torn_and_corrupt_segments_are_truncated() {
    section("journal: torn half-committed and CRC-corrupt segments truncated");
    RingFixture fixture;
    auto& ring = *fixture.ring;
    auto& device = *fixture.device;
    auto& geo = fixture.geometry;

    // A good, uncheckpointed commit in slot 1 must still replay.
    std::vector<uint8_t> good_data = make_sector_pattern(512, 31);
    JournalEntry good_entry = make_entry(0, good_data, *fixture.tags);
    dm_integrity::CommitOutcome good = ring.commit({good_entry});
    DMI_REQUIRE(good.ok);

    // A second segment whose payload byte is flipped (bit rot / torn write).
    std::vector<uint8_t> bad_data = make_sector_pattern(512, 32);
    JournalEntry bad_entry = make_entry(1, bad_data, *fixture.tags);
    dm_integrity::CommitOutcome bad = ring.commit({bad_entry});
    DMI_REQUIRE(bad.ok);
    uint64_t corrupt_offset = geo.journal_slot_byte_offset(bad.slot) + 200u;
    DMI_CHECK(device.flip_bit(corrupt_offset, 7));

    // A third segment simulated as a partial (first-sector-only) write.
    std::vector<uint8_t> partial_data = make_sector_pattern(512, 33);
    JournalEntry partial_entry = make_entry(2, partial_data, *fixture.tags);
    std::vector<uint8_t> partial_segment;
    std::string error;
    DMI_CHECK(ring.encode_segment(3, 0, {partial_entry}, partial_segment, error));
    DMI_CHECK(ring.write_raw_slot(3, partial_segment.data(),
                                   static_cast<size_t>(512), error));

    // Garbage in another slot -> BadMagic.
    std::vector<uint8_t> garbage(64, 0xabu);
    DMI_CHECK(ring.write_raw_slot(0, garbage.data(), garbage.size(), error));

    RecordingApply recorder;
    dm_integrity::RecoveryReport report = ring.recover(std::ref(recorder), /*only_uncheckpointed=*/true);
    DMI_CHECK(report.ok);

    bool saw_payload_crc = false;
    bool saw_bad_magic = false;
    for (const auto& diagnostic : report.invalid_slots) {
        if (diagnostic.reason == dm_integrity::SlotDiagnosticReason::BadPayloadCrc) {
            saw_payload_crc = true;
        }
        if (diagnostic.reason == dm_integrity::SlotDiagnosticReason::BadMagic) {
            saw_bad_magic = true;
        }
    }
    DMI_CHECK(saw_payload_crc);
    DMI_CHECK(saw_bad_magic);

    // Only the intact committed id=1 segment is replayed, in order.
    DMI_CHECK_EQ(report.replayed_commit_ids.size(), 1u);
    DMI_CHECK_EQ(report.replayed_commit_ids[0], good.commit_id);
    DMI_CHECK_EQ(recorder.calls, 1);
    DMI_CHECK_EQ(recorder.logical_lbas.size(), 1u);
    DMI_CHECK_EQ(recorder.data_blobs.size(), 1u);
    if (!recorder.logical_lbas.empty()) {
        DMI_CHECK_EQ(recorder.logical_lbas[0], 0u);
        DMI_CHECK(recorder.data_blobs[0] == good_data);
    }

    // After replay the good slot is checkpointed; a second recovery applies
    // nothing and the torn slots stay classified as invalid.
    RecordingApply second_recorder;
    dm_integrity::RecoveryReport second =
        ring.recover(std::ref(second_recorder), /*only_uncheckpointed=*/true);
    DMI_CHECK(second.ok);
    DMI_CHECK(second.replayed_commit_ids.empty());
    DMI_CHECK_EQ(second_recorder.calls, 0);
    bool still_torn = false;
    for (const auto& diagnostic : second.invalid_slots) {
        if (diagnostic.reason == dm_integrity::SlotDiagnosticReason::BadPayloadCrc) {
            still_torn = true;
        }
    }
    DMI_CHECK(still_torn);
}

static void test_header_crc_failure_classification() {
    section("journal: corrupted header detected via header CRC");
    RingFixture fixture;
    auto& ring = *fixture.ring;
    auto& device = *fixture.device;

    JournalEntry entry = make_entry(0, make_sector_pattern(512, 41), *fixture.tags);
    dm_integrity::CommitOutcome outcome = ring.commit({entry});
    DMI_REQUIRE(outcome.ok);

    // Flip a flag byte inside the header (offset 9) without fixing the CRC.
    DMI_CHECK(device.flip_bit(fixture.geometry.journal_slot_byte_offset(outcome.slot) + 9, 0));

    dm_integrity::RecoveryReport report = ring.scan();
    DMI_CHECK_EQ(report.valid_segments.size(), 0u);
    DMI_CHECK_EQ(report.invalid_slots.size(), 1u);
    DMI_CHECK(report.invalid_slots[0].reason ==
              dm_integrity::SlotDiagnosticReason::BadHeaderCrc);
}

static void test_ring_wrap_overwrite_and_64bit_flip() {
    section("journal: ring wrap overwrite across 64-bit commit id rollover");
    {
        // Long run starting two ids before UINT64_MAX: the counter flips to 0
        // and slots rotate multiple times.
        RingFixture fixture(/*tag_size=*/4, /*interleave=*/8, /*slots=*/4,
                            /*max_batch=*/1, /*initial_commit=*/UINT64_MAX - 1);
        auto& ring = *fixture.ring;

        constexpr uint32_t kCommits = 12;
        std::vector<uint64_t> ids;
        std::vector<std::vector<uint8_t>> payloads;
        for (uint32_t i = 0; i < kCommits; ++i) {
            uint64_t id = UINT64_MAX - 1u + static_cast<uint64_t>(i);
            ids.push_back(id);
            std::vector<uint8_t> data = make_sector_pattern(
                512, static_cast<uint8_t>(static_cast<unsigned>(i) * 7u + 1u));
            payloads.push_back(data);
            JournalEntry entry = make_entry(static_cast<uint64_t>(i), data, *fixture.tags);
            dm_integrity::CommitOutcome outcome = ring.commit({entry});
            DMI_CHECK(outcome.ok);
            DMI_CHECK_EQ(outcome.commit_id, id);
            DMI_CHECK_EQ(outcome.slot, static_cast<uint32_t>(id % 4u));
        }

        dm_integrity::RecoveryReport scan = ring.scan();
        DMI_CHECK(scan.ok);
        DMI_CHECK_EQ(scan.valid_segments.size(), 4u);  // one latest segment per slot
        DMI_CHECK_EQ(scan.invalid_slots.size(), 0u);

        RecordingApply recorder;
        dm_integrity::RecoveryReport report =
            ring.recover(std::ref(recorder), /*only_uncheckpointed=*/false);
        DMI_CHECK(report.ok);

        const std::vector<uint64_t> expected_tail = {ids[8], ids[9], ids[10], ids[11]};
        DMI_CHECK_EQ(report.selected_chain_ids, expected_tail);
        DMI_CHECK_EQ(report.replayed_commit_ids, expected_tail);
        DMI_CHECK_EQ(recorder.calls, 4);
        DMI_CHECK(recorder.logical_lbas ==
                  (std::vector<uint64_t>{8u, 9u, 10u, 11u}));
        for (uint32_t i = 0; i < 4; ++i) {
            DMI_CHECK(recorder.data_blobs[i] == payloads[8 + i]);
        }
        DMI_CHECK_EQ(ring.next_commit_id(), expected_tail.back() + 1u);
        DMI_CHECK_EQ(report.chains.size(), 1u);
        DMI_CHECK(!report.chains[0].crosses_64bit_wrap);
    }

    {
        // The wrap boundary itself is present in the ring: the chain must be
        // recognised as MAX-1 -> MAX -> 0 in that order.
        RingFixture fixture(4, 8, 4, 1, UINT64_MAX - 1);
        auto& ring = *fixture.ring;
        for (uint32_t i = 0; i < 3; ++i) {
            std::vector<uint8_t> data = make_sector_pattern(
                512, static_cast<uint8_t>(100u + i));
            JournalEntry entry = make_entry(i, data, *fixture.tags);
            DMI_CHECK(ring.commit({entry}).ok);
        }

        RecordingApply recorder;
        dm_integrity::RecoveryReport report =
            ring.recover(std::ref(recorder), /*only_uncheckpointed=*/false);
        DMI_CHECK(report.ok);
        const std::vector<uint64_t> expected = {UINT64_MAX - 1u, UINT64_MAX, 0u};
        DMI_CHECK_EQ(report.selected_chain_ids, expected);
        DMI_CHECK_EQ(report.replayed_commit_ids, expected);
        DMI_CHECK(recorder.logical_lbas == (std::vector<uint64_t>{0u, 1u, 2u}));
        DMI_CHECK_EQ(report.chains.size(), 1u);
        DMI_CHECK(report.chains[0].crosses_64bit_wrap);
        DMI_CHECK_EQ(ring.next_commit_id(), 1u);
    }
}

static void test_stale_residue_chain_strictly_excluded() {
    section("journal: old residue chains and gaps are never replayed");
    RingFixture fixture(4, 8, /*slots=*/8, 1, /*initial=*/10);
    auto& ring = *fixture.ring;
    std::string error;

    // Active contiguous chain ids 10..13, all checkpointed (normal steady
    // state after four completed writes).
    for (uint32_t i = 0; i < 4; ++i) {
        std::vector<uint8_t> data = make_sector_pattern(512, static_cast<uint8_t>(200u + i));
        JournalEntry entry = make_entry(i, data, *fixture.tags);
        dm_integrity::CommitOutcome outcome = ring.commit({entry});
        DMI_REQUIRE(outcome.ok);
        DMI_CHECK(ring.mark_checkpointed(outcome.slot, outcome.commit_id, error));
    }

    // Old-generation residue: a contiguous id=1,2 chain parked in slots that
    // the active rotation does not currently use (slots 0 and 6).
    JournalEntry stale1 = make_entry(20, make_sector_pattern(512, 70), *fixture.tags);
    JournalEntry stale2 = make_entry(21, make_sector_pattern(512, 71), *fixture.tags);
    std::vector<uint8_t> stale_segment;
    DMI_CHECK(ring.encode_segment(1, 0, {stale1}, stale_segment, error));
    DMI_CHECK(ring.write_raw_slot(0, stale_segment.data(), stale_segment.size(), error));
    DMI_CHECK(ring.encode_segment(2, 0, {stale2}, stale_segment, error));
    DMI_CHECK(ring.write_raw_slot(6, stale_segment.data(), stale_segment.size(), error));

    // A torn garbage slot as well.
    std::vector<uint8_t> garbage(200, 0x55u);
    DMI_CHECK(ring.write_raw_slot(7, garbage.data(), garbage.size(), error));

    dm_integrity::RecoveryReport scan = ring.scan();
    DMI_CHECK_EQ(scan.valid_segments.size(), 6u);
    DMI_CHECK_EQ(scan.invalid_slots.size(), 1u);
    DMI_CHECK(scan.invalid_slots[0].reason == dm_integrity::SlotDiagnosticReason::BadMagic);

    // Device-style recovery: select newest chain [10..13], replay only
    // uncheckpointed segments -> nothing (active chain already checkpointed;
    // the uncheckpointed stale chain must be ignored entirely).
    RecordingApply device_recorder;
    dm_integrity::RecoveryReport device_report =
        ring.recover(std::ref(device_recorder), /*only_uncheckpointed=*/true);
    DMI_CHECK(device_report.ok);
    DMI_CHECK_EQ(device_report.chains.size(), 2u);
    DMI_CHECK(device_report.selected_chain_ids ==
              (std::vector<uint64_t>{10u, 11u, 12u, 13u}));
    DMI_CHECK(device_report.replayed_commit_ids.empty());
    DMI_CHECK_EQ(device_recorder.calls, 0);

    // Explicit full replay still applies only the selected active chain.
    RecordingApply full_recorder;
    dm_integrity::RecoveryReport full_report =
        ring.recover(std::ref(full_recorder), /*only_uncheckpointed=*/false);
    DMI_CHECK(full_report.ok);
    DMI_CHECK(full_report.selected_chain_ids ==
              (std::vector<uint64_t>{10u, 11u, 12u, 13u}));
    DMI_CHECK_EQ(full_report.replayed_commit_ids.size(), 4u);
    DMI_CHECK_EQ(full_recorder.calls, 4);
    DMI_CHECK(full_recorder.logical_lbas ==
              (std::vector<uint64_t>{0u, 1u, 2u, 3u}));
}

static void test_non_contiguous_ids_form_separate_chains() {
    section("journal: commit id gaps split chains and head selection");
    RingFixture fixture(4, 8, 4, 1, /*initial=*/100);
    auto& ring = *fixture.ring;
    std::string error;

    JournalEntry older = make_entry(0, make_sector_pattern(512, 81), *fixture.tags);
    JournalEntry newer = make_entry(1, make_sector_pattern(512, 82), *fixture.tags);
    DMI_CHECK(ring.write_segment_with_id(100, {older}, 0, error));  // slot 0
    DMI_CHECK(ring.write_segment_with_id(102, {newer}, 0, error));   // slot 2

    RecordingApply recorder;
    dm_integrity::RecoveryReport report =
        ring.recover(std::ref(recorder), /*only_uncheckpointed=*/false);
    DMI_CHECK(report.ok);
    DMI_CHECK_EQ(report.chains.size(), 2u);
    DMI_CHECK(report.selected_chain_ids == (std::vector<uint64_t>{102u}));
    DMI_CHECK(report.replayed_commit_ids == (std::vector<uint64_t>{102u}));
    DMI_CHECK_EQ(recorder.calls, 1);
    if (!recorder.logical_lbas.empty()) {
        DMI_CHECK_EQ(recorder.logical_lbas[0], 1u);
    }
}

static void test_ordered_replay_marks_checkpoint() {
    section("journal: ordered replay then checkpoint flag suppresses re-replay");
    RingFixture fixture;
    auto& ring = *fixture.ring;

    JournalEntry first = make_entry(0, make_sector_pattern(512, 91), *fixture.tags);
    JournalEntry second = make_entry(1, make_sector_pattern(512, 92), *fixture.tags);
    DMI_CHECK(ring.commit({first}).ok);
    DMI_CHECK(ring.commit({second}).ok);

    RecordingApply recorder;
    dm_integrity::RecoveryReport report =
        ring.recover(std::ref(recorder), /*only_uncheckpointed=*/true);
    DMI_CHECK(report.ok);
    DMI_CHECK(report.replayed_commit_ids == (std::vector<uint64_t>{1u, 2u}));
    DMI_CHECK(recorder.logical_lbas == (std::vector<uint64_t>{0u, 1u}));

    RecordingApply again;
    dm_integrity::RecoveryReport second_report =
        ring.recover(std::ref(again), /*only_uncheckpointed=*/true);
    DMI_CHECK(second_report.ok);
    DMI_CHECK(second_report.replayed_commit_ids.empty());
    DMI_CHECK_EQ(again.calls, 0);
}

void run_journal_suite() {
    test_segment_commit_and_scan_roundtrip();
    test_torn_and_corrupt_segments_are_truncated();
    test_header_crc_failure_classification();
    test_ring_wrap_overwrite_and_64bit_flip();
    test_stale_residue_chain_strictly_excluded();
    test_non_contiguous_ids_form_separate_chains();
    test_ordered_replay_marks_checkpoint();
}

}  // namespace dmi_test
