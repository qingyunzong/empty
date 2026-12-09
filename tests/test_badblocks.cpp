#include <cstdint>

#include "mdverify/mdverify.hpp"
#include "test_framework.hpp"
#include "test_util.hpp"

using namespace mdv;
using namespace mdvtest;

MDV_TEST(badblocks_absent_when_feature_clear) {
    Bytes image = SuperblockBuilder{}.finalize_checksum().take();
    auto sb = parse_superblock_1(image);
    auto log = parse_bad_block_log(image, sb.value());
    MDV_REQUIRE(log.ok());
    MDV_REQUIRE(!log.value().present);
}

MDV_TEST(badblocks_valid_ranges_parsed) {
    SuperblockBuilder builder;
    builder.enable_badblocks(1);
    // start at 1K unit 16 -> sector 32; length 4 sectors.
    builder.set_bad_entry(0, 16, 4);
    builder.set_bad_entry(1, 64, 8);
    builder.finalize_checksum();
    Bytes image = builder.take();
    auto sb = parse_superblock_1(image);
    auto log = parse_bad_block_log(image, sb.value());
    MDV_REQUIRE(log.ok());
    MDV_REQUIRE_EQ(log.value().ranges.size(), 2u);
    MDV_REQUIRE_EQ(log.value().ranges[0].start_sector, 32u);
    MDV_REQUIRE_EQ(log.value().ranges[0].end_sector, 36u);
    for (const auto& issue : log.value().issues) {
        MDV_REQUIRE(issue.severity != Severity::Error);
    }
}

MDV_TEST(badblocks_overlapping_ranges_conflict) {
    SuperblockBuilder builder;
    builder.enable_badblocks(1);
    builder.set_bad_entry(0, 16, 16); // sectors [32, 48)
    builder.set_bad_entry(1, 20, 8);  // sectors [40, 48) overlaps
    builder.finalize_checksum();
    Bytes image = builder.take();
    auto sb = parse_superblock_1(image);
    auto log = parse_bad_block_log(image, sb.value());
    MDV_REQUIRE(log.ok());
    bool conflict = false;
    for (const auto& issue : log.value().issues) {
        if (issue.code == MetaError::OverlapConflict) conflict = true;
    }
    MDV_REQUIRE(conflict);
}

MDV_TEST(badblocks_adjacent_ranges_are_legal) {
    SuperblockBuilder builder;
    builder.enable_badblocks(1);
    builder.set_bad_entry(0, 16, 8); // sectors [32, 40)
    builder.set_bad_entry(1, 20, 8); // sectors [40, 48) adjacent
    builder.finalize_checksum();
    Bytes image = builder.take();
    auto sb = parse_superblock_1(image);
    auto log = parse_bad_block_log(image, sb.value());
    MDV_REQUIRE(log.ok());
    for (const auto& issue : log.value().issues) {
        MDV_REQUIRE(issue.code != MetaError::OverlapConflict);
    }
}

MDV_TEST(badblocks_out_of_order_flagged) {
    SuperblockBuilder builder;
    builder.enable_badblocks(1);
    builder.set_bad_entry(0, 64, 4);
    builder.set_bad_entry(1, 16, 4); // earlier start, listed second
    builder.finalize_checksum();
    Bytes image = builder.take();
    auto sb = parse_superblock_1(image);
    auto log = parse_bad_block_log(image, sb.value());
    MDV_REQUIRE(log.ok());
    bool bad_range = false;
    for (const auto& issue : log.value().issues) {
        if (issue.code == MetaError::BadRange &&
            issue.message.find("not sorted") != std::string::npos) {
            bad_range = true;
        }
    }
    MDV_REQUIRE(bad_range);
}

MDV_TEST(badblocks_numentries_beyond_capacity_rejected) {
    SuperblockBuilder builder;
    builder.enable_badblocks(1);
    put_u16(builder.buf, kSbBblogNumEntries, 1000);
    builder.finalize_checksum();
    Bytes image = builder.take();
    auto sb = parse_superblock_1(image);
    auto log = parse_bad_block_log(image, sb.value());
    MDV_REQUIRE(log.ok());
    bool oob = false;
    for (const auto& issue : log.value().issues) {
        if (issue.code == MetaError::IndexOutOfBounds) oob = true;
    }
    MDV_REQUIRE(oob);
}

MDV_TEST(badblocks_log_window_escaping_image_caught) {
    SuperblockBuilder builder;
    builder.enable_badblocks(1);
    builder.buf[kSbBblogOffset] = 0xff; // 0xff * 4K beyond the image
    builder.finalize_checksum();
    Bytes image = builder.take();
    auto sb = parse_superblock_1(image);
    auto log = parse_bad_block_log(image, sb.value());
    MDV_REQUIRE(log.ok());
    bool truncated = false;
    for (const auto& issue : log.value().issues) {
        if (issue.code == MetaError::Truncated) truncated = true;
    }
    MDV_REQUIRE(truncated);
}

MDV_TEST(badblocks_range_past_component_extent_flagged) {
    SuperblockBuilder builder;
    builder.enable_badblocks(1);
    // sb.size = 4096 sectors, data_offset = 8 -> extent 4104 sectors.
    builder.set_bad_entry(0, 4000, 200); // end 8200 > 4104
    builder.finalize_checksum();
    Bytes image = builder.take();
    auto sb = parse_superblock_1(image);
    auto log = parse_bad_block_log(image, sb.value());
    MDV_REQUIRE(log.ok());
    bool oob = false;
    for (const auto& issue : log.value().issues) {
        if (issue.code == MetaError::IndexOutOfBounds) oob = true;
    }
    MDV_REQUIRE(oob);
}
