#include <cstring>
#include <vector>

#include "dm_integrity/checksum.hpp"
#include "dm_integrity/endian.hpp"

#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace dmi_test {

namespace {

std::unique_ptr<dm_integrity::IntegrityDevice> format_fixture(
        std::shared_ptr<MemoryBlockDevice>& device, const LayoutConfig& config,
        uint32_t tag_size, const std::vector<uint8_t>* hmac_key, std::string& error) {
    device = make_memory_device(config, 64);
    auto tags = make_tags(tag_size, hmac_key);
    return dm_integrity::IntegrityDevice::format(device, config, std::move(tags), error);
}

}  // namespace

static void test_format_write_read_basic() {
    section("integrity: format, batch write and verified read");
    LayoutConfig config = make_config(4, 8, 4, 4);
    std::shared_ptr<MemoryBlockDevice> device;
    std::string error;
    auto device_engine = format_fixture(device, config, 4, nullptr, error);
    DMI_REQUIRE(device_engine != nullptr);

    std::vector<uint8_t> data0 = make_sector_pattern(512, 101);
    dm_integrity::WriteReport write0 = device_engine->write_sectors(0, data0.data(),
                                                                      data0.size());
    DMI_CHECK(write0.ok);
    DMI_CHECK_EQ(write0.commit_id, 1u);
    DMI_CHECK_EQ(write0.sectors_written, 1u);

    std::vector<uint8_t> out;
    dm_integrity::ReadReport read0 = device_engine->read_sectors(0, 1, out);
    DMI_CHECK(read0.ok());
    DMI_CHECK_EQ(read0.sectors_checked, 1u);
    DMI_CHECK(out == data0);

    std::vector<uint8_t> batch(2u * 512u);
    std::vector<uint8_t> pattern4 = make_sector_pattern(512, 201);
    std::vector<uint8_t> pattern5 = make_sector_pattern(512, 202);
    std::memcpy(batch.data(), pattern4.data(), 512);
    std::memcpy(batch.data() + 512, pattern5.data(), 512);
    dm_integrity::WriteReport write_batch =
        device_engine->write_sectors(4, batch.data(), batch.size());
    DMI_CHECK(write_batch.ok);
    DMI_CHECK_EQ(write_batch.sectors_written, 2u);
    DMI_CHECK_EQ(write_batch.commit_id, 2u);

    std::vector<uint8_t> batch_out;
    dm_integrity::ReadReport read_batch = device_engine->read_sectors(4, 2, batch_out);
    DMI_CHECK(read_batch.ok());
    DMI_CHECK(batch_out == batch);

    // Provision the whole logical space so verify_all has no unwritten
    // sectors (an unwritten sector's zero data does not match its zero tag).
    for (uint64_t lba = 0; lba < device_engine->logical_sector_count(); ++lba) {
        std::vector<uint8_t> pattern =
            make_sector_pattern(512, static_cast<uint8_t>(lba + 1u));
        DMI_CHECK(device_engine->write_sectors(lba, pattern.data(), pattern.size()).ok);
    }

    std::vector<dm_integrity::CorruptionEvent> events;
    dm_integrity::ReadReport verify = device_engine->verify_all(events);
    DMI_CHECK(verify.ok());
    DMI_CHECK(events.empty());

    std::vector<uint8_t> unused;
    dm_integrity::ReadReport bad_range =
        device_engine->read_sectors(device_engine->logical_sector_count(), 1, unused);
    DMI_CHECK(bad_range.status == dm_integrity::ReadStatus::InvalidArgument);

    std::vector<uint8_t> short_data(100, 0);
    dm_integrity::WriteReport bad_size =
        device_engine->write_sectors(0, short_data.data(), short_data.size());
    DMI_CHECK(!bad_size.ok);

    std::vector<uint8_t> too_many(8u * 512u, 0);
    dm_integrity::WriteReport too_large =
        device_engine->write_sectors(0, too_many.data(), too_many.size());
    DMI_CHECK(!too_large.ok);
}

static void test_interleave_mapping_on_real_media() {
    section("integrity: physical data/tag addresses match layout on media");
    LayoutConfig config = make_config(4, 8, 4, 4);
    std::shared_ptr<MemoryBlockDevice> device;
    std::string error;
    auto engine = format_fixture(device, config, 4, nullptr, error);
    DMI_REQUIRE(engine != nullptr);
    const LayoutGeometry& geo = engine->geometry();

    std::vector<std::vector<uint8_t>> patterns(16);
    for (uint64_t lba = 0; lba < 16; ++lba) {
        patterns[lba] = make_sector_pattern(512, static_cast<uint8_t>(10u + lba));
        dm_integrity::WriteReport report =
            engine->write_sectors(lba, patterns[lba].data(), 512);
        DMI_CHECK(report.ok);
    }

    for (uint64_t lba = 0; lba < 16; ++lba) {
        const uint64_t data_sector = geo.data_physical_sector(lba);
        std::vector<uint8_t> physical_data(512, 0);
        DMI_CHECK(device->read_sector(data_sector, physical_data.data()));
        DMI_CHECK(physical_data == patterns[lba]);

        std::vector<uint8_t> stored_tag;
        DMI_CHECK(engine->read_stored_tag(lba, stored_tag));
        DMI_CHECK_EQ(stored_tag.size(), 4u);
        uint32_t expected_crc = dm_integrity::crc32c(patterns[lba].data(),
                                                     static_cast<size_t>(512));
        DMI_CHECK_EQ(dm_integrity::get_le32(stored_tag.data()), expected_crc);

        uint8_t raw_tag[4] = {0, 0, 0, 0};
        DMI_CHECK(dm_integrity::read_byte_range(*device, geo.tag_byte_offset(lba),
                                                 raw_tag, sizeof(raw_tag)));
        DMI_CHECK(std::memcmp(raw_tag, stored_tag.data(), 4) == 0);
    }

    // Data sectors of the two touched sections must not overlap metadata.
    for (uint64_t section = 0; section < 2; ++section) {
        uint64_t meta_base = geo.section_metadata_base_sector(section);
        for (uint64_t within = 0; within < 8; ++within) {
            uint64_t lba = section * 8 + within;
            DMI_CHECK(geo.data_physical_sector(lba) >= meta_base + geo.metadata_sectors);
            DMI_CHECK(geo.data_physical_sector(lba) < meta_base + geo.section_stride_sectors);
        }
    }
}

static void test_torn_journal_recovery_end_to_end() {
    section("integrity: committed segment replay and torn segment truncation");

    // Scenario A: journal committed but checkpoint not finished (simulated power
    // loss) -> open() replays the segment atomically.
    {
        LayoutConfig config = make_config(4, 8, 4, 4);
        std::shared_ptr<MemoryBlockDevice> device;
        std::string error;
        auto engine = format_fixture(device, config, 4, nullptr, error);
        DMI_REQUIRE(engine != nullptr);

        std::vector<uint8_t> data_a = make_sector_pattern(512, 41);
        DMI_REQUIRE(engine->write_sectors(2, data_a.data(), 512).ok);

        std::vector<uint8_t> data_b = make_sector_pattern(512, 42);
        dm_integrity::Crc32cTagCalculator crc_tags;
        JournalEntry pending = make_entry(2, data_b, crc_tags);
        dm_integrity::CommitOutcome pending_commit = engine->journal().commit({pending});
        DMI_REQUIRE(pending_commit.ok);

        engine.reset();  // process "dies"; the memory media survives

        dm_integrity::RecoveryReport recovery;
        auto reopened = dm_integrity::IntegrityDevice::open(device, make_tags(4), recovery,
                                                            error);
        DMI_REQUIRE(reopened != nullptr);
        DMI_CHECK(recovery.ok);
        DMI_CHECK_EQ(recovery.replayed_commit_ids.size(), 1u);
        DMI_CHECK_EQ(recovery.replayed_commit_ids[0], pending_commit.commit_id);

        std::vector<uint8_t> out;
        dm_integrity::ReadReport read = reopened->read_sectors(2, 1, out);
        DMI_CHECK(read.ok());
        DMI_CHECK(out == data_b);

        reopened.reset();
        dm_integrity::RecoveryReport second_recovery;
        auto third = dm_integrity::IntegrityDevice::open(device, make_tags(4),
                                                         second_recovery, error);
        DMI_REQUIRE(third != nullptr);
        DMI_CHECK(second_recovery.replayed_commit_ids.empty());
        std::vector<uint8_t> out2;
        DMI_CHECK(third->read_sectors(2, 1, out2).ok());
        DMI_CHECK(out2 == data_b);
    }

    // Scenario B: the pending segment is torn/corrupt -> truncated and the
    // last fully checkpointed state (pattern A) is served.
    {
        LayoutConfig config = make_config(4, 8, 4, 4);
        std::shared_ptr<MemoryBlockDevice> device;
        std::string error;
        auto engine = format_fixture(device, config, 4, nullptr, error);
        DMI_REQUIRE(engine != nullptr);

        std::vector<uint8_t> data_a = make_sector_pattern(512, 51);
        DMI_REQUIRE(engine->write_sectors(0, data_a.data(), 512).ok);

        std::vector<uint8_t> data_b = make_sector_pattern(512, 52);
        dm_integrity::Crc32cTagCalculator crc_tags;
        JournalEntry pending = make_entry(0, data_b, crc_tags);
        dm_integrity::CommitOutcome pending_commit = engine->journal().commit({pending});
        DMI_REQUIRE(pending_commit.ok);

        uint64_t tear_byte =
            engine->geometry().journal_slot_byte_offset(pending_commit.slot) + 256u;
        DMI_CHECK(device->flip_bit(tear_byte, 0));

        engine.reset();

        dm_integrity::RecoveryReport recovery;
        auto reopened = dm_integrity::IntegrityDevice::open(device, make_tags(4), recovery,
                                                            error);
        DMI_REQUIRE(reopened != nullptr);
        DMI_CHECK(recovery.ok);
        bool saw_torn = false;
        for (const auto& diagnostic : recovery.invalid_slots) {
            if (diagnostic.reason == dm_integrity::SlotDiagnosticReason::BadPayloadCrc) {
                saw_torn = true;
            }
        }
        DMI_CHECK(saw_torn);
        DMI_CHECK(recovery.replayed_commit_ids.empty());

        std::vector<uint8_t> out;
        dm_integrity::ReadReport read = reopened->read_sectors(0, 1, out);
        DMI_CHECK(read.ok());
        DMI_CHECK(out == data_a);
    }
}

static void test_ring_wrap_overwrite_end_to_end() {
    section("integrity: more writes than slots rotate and overwrite ring");
    LayoutConfig config = make_config(4, 8, 4, 2);
    std::shared_ptr<MemoryBlockDevice> device;
    std::string error;
    auto engine = format_fixture(device, config, 4, nullptr, error);
    DMI_REQUIRE(engine != nullptr);

    constexpr uint32_t kWriteCount = 24;
    std::vector<std::vector<uint8_t>> patterns(kWriteCount);
    for (uint32_t i = 0; i < kWriteCount; ++i) {
        patterns[i] = make_sector_pattern(512, static_cast<uint8_t>(i + 1u));
        dm_integrity::WriteReport report =
            engine->write_sectors(static_cast<uint64_t>(i), patterns[i].data(), 512);
        DMI_CHECK(report.ok);
    }

    engine.reset();
    dm_integrity::RecoveryReport recovery;
    auto reopened = dm_integrity::IntegrityDevice::open(device, make_tags(4), recovery, error);
    DMI_REQUIRE(reopened != nullptr);
    DMI_CHECK(recovery.ok);
    DMI_CHECK(recovery.invalid_slots.empty());
    DMI_CHECK(recovery.replayed_commit_ids.empty());

    for (uint32_t i = 0; i < kWriteCount; ++i) {
        std::vector<uint8_t> out;
        dm_integrity::ReadReport read =
            reopened->read_sectors(static_cast<uint64_t>(i), 1, out);
        DMI_CHECK(read.ok());
        DMI_CHECK(out == patterns[i]);
    }
}

static void test_commit_id_64bit_wrap_end_to_end() {
    section("integrity: commit id rollover UINT64_MAX -> 0 across full stack");
    LayoutConfig config = make_config(4, 8, 4, 1);
    config.initial_commit_id = UINT64_MAX - 2u;
    std::shared_ptr<MemoryBlockDevice> device;
    device = make_memory_device(config, 64);
    std::string error;
    auto engine = dm_integrity::IntegrityDevice::format(device, config, make_tags(4), error);
    DMI_REQUIRE(engine != nullptr);

    std::vector<std::vector<uint8_t>> patterns(6);
    for (uint32_t i = 0; i < 6; ++i) {
        patterns[i] = make_sector_pattern(512, static_cast<uint8_t>(60u + i));
        dm_integrity::WriteReport report =
            engine->write_sectors(i, patterns[i].data(), 512);
        DMI_CHECK(report.ok);
        uint64_t expected_id = UINT64_MAX - 2u + static_cast<uint64_t>(i);
        DMI_CHECK_EQ(report.commit_id, expected_id);
    }

    engine.reset();
    dm_integrity::RecoveryReport recovery;
    auto reopened = dm_integrity::IntegrityDevice::open(device, make_tags(4), recovery, error);
    DMI_REQUIRE(reopened != nullptr);
    DMI_CHECK(recovery.ok);
    bool crosses_wrap = false;
    for (const dm_integrity::CommitChain& chain : recovery.chains) {
        if (chain.crosses_64bit_wrap) {
            crosses_wrap = true;
        }
    }
    DMI_CHECK(crosses_wrap);
    DMI_CHECK(recovery.replayed_commit_ids.empty());

    for (uint32_t i = 0; i < 6; ++i) {
        std::vector<uint8_t> out;
        DMI_CHECK(reopened->read_sectors(i, 1, out).ok());
        DMI_CHECK(out == patterns[i]);
    }
}

static void test_silent_bit_rot_in_data_detected_with_lba_and_tags() {
    section("integrity: data bit rot reports exact LBA and expected/actual tags");
    LayoutConfig config = make_config(4, 8, 4, 4);
    std::shared_ptr<MemoryBlockDevice> device;
    std::string error;
    auto engine = format_fixture(device, config, 4, nullptr, error);
    DMI_REQUIRE(engine != nullptr);

    const uint64_t base_lba = 10;
    constexpr uint32_t sector_count = 6;
    std::vector<std::vector<uint8_t>> patterns(sector_count);

    // Fully provision the device first; the six target sectors are then
    // rewritten with their own known patterns.
    for (uint64_t lba = 0; lba < engine->logical_sector_count(); ++lba) {
        std::vector<uint8_t> pattern =
            make_sector_pattern(512, static_cast<uint8_t>(0x40u + (lba & 0x3fu)));
        DMI_CHECK(engine->write_sectors(lba, pattern.data(), pattern.size()).ok);
    }

    for (uint32_t i = 0; i < sector_count; ++i) {
        patterns[i] = make_sector_pattern(512, static_cast<uint8_t>(80u + i));
        DMI_CHECK(engine->write_sectors(base_lba + i, patterns[i].data(), 512).ok);
    }

    const uint64_t rot_lba = base_lba + 3;
    const uint64_t rot_data_sector = engine->geometry().data_physical_sector(rot_lba);
    const uint64_t rot_byte_offset = rot_data_sector * 512u + 256u;
    DMI_CHECK(device->flip_bit(rot_byte_offset, 3));

    std::vector<uint8_t> out;
    dm_integrity::ReadReport read = engine->read_sectors(base_lba, sector_count, out);
    DMI_CHECK(read.status == dm_integrity::ReadStatus::Corruption);
    DMI_CHECK_EQ(read.sectors_checked, sector_count);
    DMI_CHECK_EQ(read.corruptions.size(), 1u);

    const dm_integrity::CorruptionEvent& event = read.corruptions[0];
    DMI_CHECK_EQ(event.logical_sector, rot_lba);
    DMI_CHECK(event.tags_differ());
    DMI_CHECK_EQ(event.stored_tag.size(), 4u);
    DMI_CHECK_EQ(event.computed_tag.size(), 4u);

    uint32_t expected_stored_crc =
        dm_integrity::crc32c(patterns[3].data(), static_cast<size_t>(512));
    DMI_CHECK_EQ(dm_integrity::get_le32(event.stored_tag.data()), expected_stored_crc);

    std::vector<uint8_t> rotted_sector(512, 0);
    DMI_CHECK(device->read_sector(rot_data_sector, rotted_sector.data()));
    uint32_t expected_actual_crc =
        dm_integrity::crc32c(rotted_sector.data(), static_cast<size_t>(512));
    DMI_CHECK_EQ(dm_integrity::get_le32(event.computed_tag.data()), expected_actual_crc);
    DMI_CHECK(event.stored_tag != event.computed_tag);
    DMI_CHECK(!event.diff_hex().empty());

    // Raw output still contains the rotted bytes at the correct slice.
    DMI_CHECK_EQ(out[static_cast<size_t>(3) * 512u + 256u], rotted_sector[256]);
    DMI_CHECK(out[static_cast<size_t>(3) * 512u + 256u] != patterns[3][256]);

    // Whole-device verification pinpoints the same single sector.
    std::vector<dm_integrity::CorruptionEvent> events;
    dm_integrity::ReadReport verify = engine->verify_all(events);
    DMI_CHECK(verify.has_corruption());
    DMI_CHECK_EQ(events.size(), 1u);
    DMI_CHECK_EQ(events[0].logical_sector, rot_lba);
}

static void test_bit_rot_in_tag_detected_both_directions() {
    section("integrity: tag sector bit rot reports stored vs recomputed tag");
    LayoutConfig config = make_config(4, 8, 4, 4);
    std::shared_ptr<MemoryBlockDevice> device;
    std::string error;
    auto engine = format_fixture(device, config, 4, nullptr, error);
    DMI_REQUIRE(engine != nullptr);

    const uint64_t lba = 20;
    std::vector<uint8_t> pattern = make_sector_pattern(512, 91);
    DMI_REQUIRE(engine->write_sectors(lba, pattern.data(), 512).ok);

    const uint64_t tag_offset = engine->geometry().tag_byte_offset(lba);
    DMI_CHECK(device->flip_bit(tag_offset, 1));  // corrupt tag byte 0

    std::vector<uint8_t> out;
    dm_integrity::ReadReport read = engine->read_sectors(lba, 1, out);
    DMI_CHECK(read.status == dm_integrity::ReadStatus::Corruption);
    DMI_CHECK_EQ(read.corruptions.size(), 1u);
    const dm_integrity::CorruptionEvent& event = read.corruptions[0];
    DMI_CHECK_EQ(event.logical_sector, lba);
    DMI_CHECK_EQ(event.computed_tag.size(), 4u);
    DMI_CHECK_EQ(dm_integrity::get_le32(event.computed_tag.data()),
                 dm_integrity::crc32c(pattern.data(), 512));
    DMI_CHECK(event.stored_tag != event.computed_tag);
    DMI_CHECK_EQ(event.differing_tag_bytes.size(), 1u);
    DMI_CHECK_EQ(event.differing_tag_bytes[0], 0u);
}

static void test_multiple_rot_events_reported_sorted() {
    section("integrity: multiple bit rots produce sorted per-LBA events");
    LayoutConfig config = make_config(4, 8, 4, 4);
    std::shared_ptr<MemoryBlockDevice> device;
    std::string error;
    auto engine = format_fixture(device, config, 4, nullptr, error);
    DMI_REQUIRE(engine != nullptr);

    for (uint64_t lba = 0; lba < engine->logical_sector_count(); ++lba) {
        std::vector<uint8_t> pattern =
            make_sector_pattern(512, static_cast<uint8_t>(lba + 1u));
        DMI_CHECK(engine->write_sectors(lba, pattern.data(), pattern.size()).ok);
    }

    for (uint64_t lba = 0; lba < 8; ++lba) {
        std::vector<uint8_t> pattern = make_sector_pattern(512, static_cast<uint8_t>(lba + 1));
        DMI_CHECK(engine->write_sectors(lba, pattern.data(), 512).ok);
    }

    DMI_CHECK(device->flip_bit(engine->geometry().data_physical_sector(1) * 512u + 77, 2));
    DMI_CHECK(device->flip_bit(engine->geometry().data_physical_sector(6) * 512u + 300, 5));

    std::vector<dm_integrity::CorruptionEvent> events;
    dm_integrity::ReadReport report = engine->verify_all(events);
    DMI_CHECK(report.has_corruption());
    DMI_CHECK_EQ(events.size(), 2u);
    DMI_CHECK_EQ(events[0].logical_sector, 1u);
    DMI_CHECK_EQ(events[1].logical_sector, 6u);
    for (const auto& event : events) {
        DMI_CHECK(event.tags_differ());
    }
}

static void test_hmac_tag_sizes_with_rot() {
    section("integrity: HMAC-SHA256 truncated tags (16/32) and rot detection");
    const std::vector<uint8_t> key = {1, 2, 3, 4, 5, 6, 7, 8};
    const uint32_t tag_sizes[] = {16u, 32u};
    for (uint32_t tag_size : tag_sizes) {
        LayoutConfig config = make_config(tag_size, 8, 4, 2);
        std::shared_ptr<MemoryBlockDevice> device;
        std::string error;
        auto engine = format_fixture(device, config, tag_size, &key, error);
        DMI_REQUIRE(engine != nullptr);

        const uint64_t lba = 3;
        std::vector<uint8_t> pattern = make_sector_pattern(512, 77);
        DMI_CHECK(engine->write_sectors(lba, pattern.data(), 512).ok);

        std::vector<uint8_t> out;
        DMI_CHECK(engine->read_sectors(lba, 1, out).ok());
        DMI_CHECK(out == pattern);

        DMI_CHECK(device->flip_bit(
            engine->geometry().data_physical_sector(lba) * 512u + 10, 0));
        dm_integrity::ReadReport read = engine->read_sectors(lba, 1, out);
        DMI_CHECK(read.status == dm_integrity::ReadStatus::Corruption);
        DMI_CHECK_EQ(read.corruptions.size(), 1u);
        DMI_CHECK_EQ(read.corruptions[0].logical_sector, lba);
        DMI_CHECK_EQ(read.corruptions[0].stored_tag.size(), tag_size);
        DMI_CHECK_EQ(read.corruptions[0].computed_tag.size(), tag_size);
        DMI_CHECK(!read.corruptions[0].differing_tag_bytes.empty());
    }
}

void run_integrity_suite() {
    test_format_write_read_basic();
    test_interleave_mapping_on_real_media();
    test_torn_journal_recovery_end_to_end();
    test_ring_wrap_overwrite_end_to_end();
    test_commit_id_64bit_wrap_end_to_end();
    test_silent_bit_rot_in_data_detected_with_lba_and_tags();
    test_bit_rot_in_tag_detected_both_directions();
    test_multiple_rot_events_reported_sorted();
    test_hmac_tag_sizes_with_rot();
}

}  // namespace dmi_test
