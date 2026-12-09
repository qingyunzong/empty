#include <cstdint>
#include <span>

#include "mdverify/mdverify.hpp"
#include "test_framework.hpp"
#include "test_util.hpp"

using namespace mdv;
using namespace mdvtest;

MDV_TEST(superblock_truncated_image_is_hard_error) {
    Bytes tiny(64, 0);
    auto result = parse_superblock_1(tiny);
    MDV_REQUIRE(!result.ok());
    MDV_REQUIRE_EQ(result.error().code, MetaError::Truncated);
}

MDV_TEST(superblock_bad_magic_is_hard_error) {
    Bytes image = SuperblockBuilder{}.take();
    put_u32(image, kSbMagic, 0xdeadbeef);
    auto result = parse_superblock_1(image);
    MDV_REQUIRE(!result.ok());
    MDV_REQUIRE_EQ(result.error().code, MetaError::BadMagic);
}

MDV_TEST(superblock_valid_image_checksum_verified) {
    Bytes image = SuperblockBuilder{}.set_role(0, 0).set_role(1, 1)
                      .finalize_checksum().take();
    auto result = parse_superblock_1(image);
    MDV_REQUIRE(result.ok());
    const auto& sb = result.value();
    MDV_REQUIRE(sb.checksum_checked);
    MDV_REQUIRE(sb.checksum_verified);
    MDV_REQUIRE_EQ(sb.roles.size(), 4u);
    MDV_REQUIRE_EQ(sb.roles[0].role, 0);
    MDV_REQUIRE_EQ(sb.roles[1].role, 1);
    MDV_REQUIRE(sb.roles[0].is_data_role);
}

MDV_TEST(superblock_corrupted_checksum_detected) {
    Bytes image = SuperblockBuilder{}.set_role(0, 0).set_role(1, 1)
                      .finalize_checksum().take();
    // Flip a payload byte without recomputing the checksum.
    image[kSbChunksize] ^= 0x10;
    auto result = parse_superblock_1(image);
    MDV_REQUIRE(result.ok());
    MDV_REQUIRE(!result.value().checksum_verified);
    bool found = false;
    for (const auto& issue : result.value().issues) {
        if (issue.code == MetaError::ChecksumMismatch) found = true;
    }
    MDV_REQUIRE(found);
}

MDV_TEST(superblock_role_index_out_of_bounds_flagged) {
    Bytes image = SuperblockBuilder{}.set_role(0, 7).finalize_checksum().take();
    auto result = parse_superblock_1(image);
    MDV_REQUIRE(result.ok());
    bool found = false;
    for (const auto& issue : result.value().issues) {
        if (issue.code == MetaError::IndexOutOfBounds) found = true;
    }
    MDV_REQUIRE(found);
}

MDV_TEST(superblock_special_roles_are_not_out_of_bounds) {
    Bytes image = SuperblockBuilder{}
                      .set_role(0, kRoleFaulty)
                      .set_role(1, kRoleSpare)
                      .set_role(2, kRoleReplacement)
                      .finalize_checksum()
                      .take();
    auto result = parse_superblock_1(image);
    MDV_REQUIRE(result.ok());
    for (const auto& role : result.value().roles) {
        if (role.slot < 3) MDV_REQUIRE(role.is_special);
    }
    for (const auto& issue : result.value().issues) {
        MDV_REQUIRE(issue.code != MetaError::IndexOutOfBounds);
    }
}

MDV_TEST(superblock_huge_max_dev_is_capped_not_allocated) {
    SuperblockBuilder builder;
    put_u32(builder.buf, kSbMaxDev, 0xfffffff0u);
    Bytes image = builder.take();
    SuperblockParseOptions options;
    options.max_role_slots = 16;
    auto result = parse_superblock_1(image, options);
    MDV_REQUIRE(result.ok());
    const auto& sb = result.value();
    MDV_REQUIRE(sb.max_dev_capped);
    MDV_REQUIRE_EQ(sb.roles.size(), 16u);
    bool capped_issue = false;
    for (const auto& issue : sb.issues) {
        if (issue.code == MetaError::AllocationLimit) capped_issue = true;
    }
    MDV_REQUIRE(capped_issue);
}

MDV_TEST(superblock_roles_truncated_image_reports_truncation) {
    // max_dev says 32 slots but the image is only the fixed header.
    SuperblockBuilder builder;
    builder.max_dev = 32;
    put_u32(builder.buf, kSbMaxDev, 32);
    Bytes image(builder.buf.begin(),
                builder.buf.begin() + kSuperblockFixedBytes);
    auto result = parse_superblock_1(image);
    MDV_REQUIRE(result.ok());
    bool truncated = false;
    for (const auto& issue : result.value().issues) {
        if (issue.code == MetaError::Truncated) truncated = true;
    }
    MDV_REQUIRE(truncated);
}

MDV_TEST(superblock_events_hi_mismatch_flagged) {
    Bytes image = SuperblockBuilder{}.finalize_checksum().take();
    put_u32(image, kSbEvents, 0x00000005ULL);
    put_u32(image, kSbEventsHi, 0x99999999u);
    auto result = parse_superblock_1(image);
    MDV_REQUIRE(result.ok());
    bool found = false;
    for (const auto& issue : result.value().issues) {
        if (issue.code == MetaError::BadRange &&
            issue.message.find("events_hi") != std::string::npos) {
            found = true;
        }
    }
    MDV_REQUIRE(found);
}
