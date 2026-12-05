#include <cstring>
#include <string>
#include <vector>

#include "dm_integrity/checksum.hpp"
#include "dm_integrity/endian.hpp"

#include "test_framework.hpp"
#include "test_helpers.hpp"

namespace dmi_test {

static void test_baseline_mapping() {
    section("layout: baseline interleave=8 tag=4 exact addresses");
    LayoutConfig config = make_config(/*tag_size=*/4, /*interleave=*/8,
                                      /*slots=*/2, /*max_batch=*/2);

    const uint64_t required = dm_integrity::required_device_sectors_for_logical(config, 32);
    DMI_CHECK_EQ(required, 43u);

    auto device = make_memory_device_fixed(required);
    LayoutGeometry geo;
    std::string error;
    DMI_CHECK(dm_integrity::build_layout_geometry(config, device->sector_count(), geo, error));
    if (!error.empty()) {
        std::fprintf(stderr, "geometry error: %s\n", error.c_str());
    }

    DMI_CHECK_EQ(geo.slot_sectors, 3u);
    DMI_CHECK_EQ(geo.journal_sectors, 6u);
    DMI_CHECK_EQ(geo.journal_base_sector, 1u);
    DMI_CHECK_EQ(geo.interleave_base_sector, 7u);
    DMI_CHECK_EQ(geo.metadata_sectors, 1u);
    DMI_CHECK_EQ(geo.section_stride_sectors, 9u);
    DMI_CHECK_EQ(geo.interleave_count, 4u);
    DMI_CHECK_EQ(geo.logical_sector_count, 32u);
    DMI_CHECK_EQ(geo.journal_slot_byte_offset(0), 512u);
    DMI_CHECK_EQ(geo.journal_slot_byte_offset(1), 2048u);

    auto reference_data_sector = [&](uint64_t lba) -> uint64_t {
        uint64_t section = lba / config.interleave_sectors;
        uint64_t within = lba % config.interleave_sectors;
        return geo.interleave_base_sector + section * geo.section_stride_sectors +
               geo.metadata_sectors + within;
    };
    auto reference_tag_offset = [&](uint64_t lba) -> uint64_t {
        uint64_t section = lba / config.interleave_sectors;
        uint64_t within = lba % config.interleave_sectors;
        uint64_t metadata_base =
            (geo.interleave_base_sector + section * geo.section_stride_sectors) *
            config.sector_size;
        return metadata_base + within * config.tag_size;
    };

    for (uint64_t lba = 0; lba < geo.logical_sector_count; ++lba) {
        DMI_CHECK_EQ(geo.data_physical_sector(lba), reference_data_sector(lba));
        DMI_CHECK_EQ(geo.tag_byte_offset(lba), reference_tag_offset(lba));

        uint64_t first_sector = 0;
        uint32_t offset_in_sector = 0;
        uint32_t spanned = 0;
        geo.tag_sector_location(lba, first_sector, offset_in_sector, spanned);
        DMI_CHECK_EQ(first_sector * config.sector_size + offset_in_sector,
                     reference_tag_offset(lba));
        DMI_CHECK_EQ(spanned, 1u);
    }

    // Hand-checked anchor values from the task formula.
    DMI_CHECK_EQ(geo.data_physical_sector(0), 8u);
    DMI_CHECK_EQ(geo.tag_byte_offset(0), 7u * 512u);
    DMI_CHECK_EQ(geo.data_physical_sector(7), 15u);
    DMI_CHECK_EQ(geo.tag_byte_offset(7), 7u * 512u + 7u * 4u);
    DMI_CHECK_EQ(geo.data_physical_sector(8), 17u);
    DMI_CHECK_EQ(geo.tag_byte_offset(8), 16u * 512u);
    // lba 31 -> section 3, within 7: meta base = 7 + 3*9 = 34; data = 34+1+7.
    DMI_CHECK_EQ(geo.data_physical_sector(31), 7u + 3u * 9u + 1u + 7u);
}

static void test_standard_tag_sizes_never_straddle() {
    section("layout: tag sizes 4/16/32 pack within metadata sectors");
    const uint32_t tag_sizes[] = {4u, 16u, 32u};
    for (uint32_t tag_size : tag_sizes) {
        LayoutConfig config = make_config(tag_size, /*interleave=*/16, /*slots=*/2,
                                           /*max_batch=*/1);
        auto device = make_memory_device(config, 64);
        LayoutGeometry geo;
        std::string error;
        DMI_CHECK(dm_integrity::build_layout_geometry(config, device->sector_count(), geo, error));

        DMI_CHECK_EQ(geo.metadata_sectors, 1u);
        for (uint64_t lba = 0; lba < geo.logical_sector_count; ++lba) {
            uint64_t first_sector = 0;
            uint32_t offset = 0;
            uint32_t spanned = 0;
            geo.tag_sector_location(lba, first_sector, offset, spanned);
            DMI_CHECK_EQ(spanned, 1u);
            uint64_t within = lba % config.interleave_sectors;
            DMI_CHECK_EQ(offset, static_cast<uint32_t>(within * tag_size % config.sector_size));
        }

        // End-to-end byte packing/unpacking through the sector interface.
        const uint64_t section = 0;
        for (uint64_t within = 0; within < config.interleave_sectors; ++within) {
            uint64_t lba = section * config.interleave_sectors + within;
            std::vector<uint8_t> tag(tag_size);
            for (uint32_t b = 0; b < tag_size; ++b) {
                tag[b] = static_cast<uint8_t>(0x30u + within + b);
            }
            DMI_CHECK(dm_integrity::write_byte_range(*device, geo.tag_byte_offset(lba),
                                                      tag.data(), tag.size()));
        }
        for (uint64_t within = 0; within < config.interleave_sectors; ++within) {
            uint64_t lba = within;
            std::vector<uint8_t> got(tag_size, 0);
            DMI_CHECK(dm_integrity::read_byte_range(*device, geo.tag_byte_offset(lba),
                                                    got.data(), got.size()));
            for (uint32_t b = 0; b < tag_size; ++b) {
                DMI_CHECK_EQ(got[b], static_cast<uint8_t>(0x30u + within + b));
            }
        }
    }
}

static void test_cross_sector_tag_packing() {
    section("layout: non-divisor tag lengths cross metadata sector boundaries");
    const uint32_t tag_sizes[] = {12u, 20u, 24u};
    for (uint32_t tag_size : tag_sizes) {
        // 64 tags make every chosen length spill across at least one 512-byte
        // metadata sector boundary (480/1280/1536 tag bytes respectively).
        LayoutConfig config = make_config(tag_size, /*interleave=*/64, /*slots=*/2,
                                           /*max_batch=*/1);
        auto device = make_memory_device(config, 128);
        LayoutGeometry geo;
        std::string error;
        DMI_CHECK(dm_integrity::build_layout_geometry(config, device->sector_count(), geo, error));

        const uint64_t expected_tag_bytes = config.interleave_sectors * tag_size;
        DMI_CHECK_EQ(geo.metadata_sectors,
                     (expected_tag_bytes + config.sector_size - 1u) / config.sector_size);

        bool found_straddle = false;
        for (uint64_t within = 0; within < config.interleave_sectors; ++within) {
            uint64_t lba = within;  // section 0
            uint64_t first_sector = 0;
            uint32_t offset = 0;
            uint32_t spanned = 0;
            geo.tag_sector_location(lba, first_sector, offset, spanned);
            if (spanned > 1u) {
                found_straddle = true;
                DMI_CHECK(first_sector >= geo.section_metadata_base_sector(0));
                DMI_CHECK(first_sector < geo.section_metadata_base_sector(0) +
                                              geo.metadata_sectors);
                DMI_CHECK(static_cast<uint64_t>(offset) + tag_size > config.sector_size);
            }
        }
        DMI_CHECK(found_straddle);

        // Pack every tag of section 0 with a per-tag pattern.
        std::vector<std::vector<uint8_t>> expected_tags(config.interleave_sectors);
        for (uint64_t within = 0; within < config.interleave_sectors; ++within) {
            expected_tags[within].assign(tag_size, 0);
            for (uint32_t b = 0; b < tag_size; ++b) {
                expected_tags[within][b] =
                    static_cast<uint8_t>(static_cast<unsigned>(within) * 7u + b * 11u + 0x20u);
            }
            DMI_CHECK(dm_integrity::write_byte_range(
                *device, geo.tag_byte_offset(within), expected_tags[within].data(), tag_size));
        }

        // Read every tag back through the straddling-aware byte helper.
        for (uint64_t within = 0; within < config.interleave_sectors; ++within) {
            std::vector<uint8_t> got(tag_size, 0);
            DMI_CHECK(dm_integrity::read_byte_range(*device, geo.tag_byte_offset(within),
                                                    got.data(), got.size()));
            DMI_CHECK(got == expected_tags[within]);
        }

        // Physical split check for the first straddling tag: its two halves
        // must land in adjacent metadata sectors and neighbours stay intact.
        uint64_t straddle_within = 0;
        uint64_t straddle_lba = 0;
        uint64_t first_sector = 0;
        uint32_t offset = 0;
        uint32_t spanned = 0;
        for (uint64_t within = 0; within < config.interleave_sectors; ++within) {
            geo.tag_sector_location(within, first_sector, offset, spanned);
            if (spanned > 1u) {
                straddle_within = within;
                straddle_lba = within;
                break;
            }
        }
        std::vector<uint8_t> sector_a(config.sector_size, 0);
        std::vector<uint8_t> sector_b(config.sector_size, 0);
        DMI_CHECK(device->read_sector(first_sector, sector_a.data()));
        DMI_CHECK(device->read_sector(first_sector + 1, sector_b.data()));
        const std::vector<uint8_t>& expected = expected_tags[straddle_lba];
        const size_t first_half = config.sector_size - offset;
        DMI_CHECK(first_half < tag_size);
        DMI_CHECK(std::memcmp(sector_a.data() + offset, expected.data(), first_half) == 0);
        DMI_CHECK(std::memcmp(sector_b.data(), expected.data() + first_half,
                              tag_size - first_half) == 0);

        // The tag immediately before the straddler must be fully preserved.
        if (straddle_within > 0) {
            uint64_t prev_lba = straddle_lba - 1;
            std::vector<uint8_t> prev_got(tag_size, 0);
            DMI_CHECK(dm_integrity::read_byte_range(*device, geo.tag_byte_offset(prev_lba),
                                                    prev_got.data(), prev_got.size()));
            DMI_CHECK(prev_got == expected_tags[prev_lba]);
        }
    }
}

static void test_non_power_of_two_interleave() {
    section("layout: non-power-of-two interleave count arithmetic");
    LayoutConfig config = make_config(/*tag_size=*/16, /*interleave=*/13, /*slots=*/3,
                                      /*max_batch=*/2);
    auto device = make_memory_device(config, 39);  // exactly 3 sections
    LayoutGeometry geo;
    std::string error;
    DMI_CHECK(dm_integrity::build_layout_geometry(config, device->sector_count(), geo, error));
    DMI_CHECK_EQ(geo.interleave_count, 3u);
    DMI_CHECK_EQ(geo.logical_sector_count, 39u);
    DMI_CHECK(geo.usable_device_sectors <= device->sector_count());

    for (uint64_t section = 0; section < 3; ++section) {
        uint64_t meta_base = geo.section_metadata_base_sector(section);
        for (uint64_t within = 0; within < 13; ++within) {
            uint64_t lba = section * 13 + within;
            DMI_CHECK_EQ(geo.data_physical_sector(lba), meta_base + geo.metadata_sectors + within);
            DMI_CHECK(geo.data_physical_sector(lba) >= meta_base + geo.metadata_sectors);
            DMI_CHECK(geo.data_physical_sector(lba) < meta_base + geo.section_stride_sectors);
        }
        // Sections are strictly disjoint and ordered.
        if (section + 1 < 3) {
            uint64_t next_meta = geo.section_metadata_base_sector(section + 1);
            DMI_CHECK_EQ(next_meta, meta_base + geo.section_stride_sectors);
        }
    }
}

static void test_superblock_roundtrip_and_validation() {
    section("layout: superblock serialize/parse and config validation");
    LayoutConfig config = make_config(32, 16, 4, 4);
    auto device = make_memory_device(config, 64);
    LayoutGeometry geo;
    std::string error;
    DMI_CHECK(dm_integrity::build_layout_geometry(config, device->sector_count(), geo, error));
    DMI_CHECK(dm_integrity::write_superblock(*device, geo, error));

    LayoutConfig parsed_config;
    LayoutGeometry parsed_geo;
    DMI_CHECK(dm_integrity::read_superblock(*device, parsed_config, parsed_geo, error));
    DMI_CHECK_EQ(parsed_config.tag_size, 32u);
    DMI_CHECK_EQ(parsed_config.interleave_sectors, 16u);
    DMI_CHECK_EQ(parsed_config.journal_slots, 4u);
    DMI_CHECK_EQ(parsed_geo.logical_sector_count, geo.logical_sector_count);
    DMI_CHECK_EQ(parsed_geo.data_physical_sector(10), geo.data_physical_sector(10));
    DMI_CHECK_EQ(parsed_geo.tag_byte_offset(10), geo.tag_byte_offset(10));

    // Fresh device without superblock is rejected.
    auto fresh = make_memory_device_fixed(64);
    LayoutConfig empty_config;
    LayoutGeometry empty_geo;
    DMI_CHECK(!dm_integrity::read_superblock(*fresh, empty_config, empty_geo, error));

    // Corrupt the superblock CRC -> rejected.
    DMI_CHECK(device->flip_bit(dm_integrity::kSuperblockCrcOffset + 1, 0));
    DMI_CHECK(!dm_integrity::read_superblock(*device, parsed_config, parsed_geo, error));

    LayoutConfig bad;
    bad.tag_size = 0;
    DMI_CHECK(!dm_integrity::validate_layout_config(bad, error));
    bad = make_config();
    bad.journal_slots = 0;
    DMI_CHECK(!dm_integrity::validate_layout_config(bad, error));
    bad = make_config();
    bad.sector_size = 100;
    DMI_CHECK(!dm_integrity::validate_layout_config(bad, error));
    bad = make_config();
    bad.max_batch_sectors = 0;
    DMI_CHECK(!dm_integrity::validate_layout_config(bad, error));
}

void run_layout_suite() {
    test_baseline_mapping();
    test_standard_tag_sizes_never_straddle();
    test_cross_sector_tag_packing();
    test_non_power_of_two_interleave();
    test_superblock_roundtrip_and_validation();
}

}  // namespace dmi_test
