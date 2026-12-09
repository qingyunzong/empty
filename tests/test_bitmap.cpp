#include <cstdint>

#include "mdverify/mdverify.hpp"
#include "test_framework.hpp"
#include "test_util.hpp"

using namespace mdv;
using namespace mdvtest;

MDV_TEST(bitmap_truncated_and_bad_magic) {
    Bytes tiny(16, 0);
    MDV_REQUIRE(!parse_bitmap(tiny).ok());
    Bytes bad = build_v3_bitmap(64, {});
    put_u32(bad, kBmMagic, 0x12345678u);
    auto result = parse_bitmap(bad);
    MDV_REQUIRE(!result.ok());
    MDV_REQUIRE_EQ(result.error().code, MetaError::BadMagic);
}

MDV_TEST(bitmap_unsupported_legacy_version) {
    Bytes image = build_v3_bitmap(64, {});
    put_u32(image, kBmVersion, kBitmapVersionCluster << 28);
    auto result = parse_bitmap(image);
    MDV_REQUIRE(!result.ok());
    MDV_REQUIRE_EQ(result.error().code, MetaError::UnsupportedVersion);
}

MDV_TEST(bitmap_v3_scans_set_bits_lsb_first) {
    Bytes image = build_v3_bitmap(10000, {0, 7, 8, 9999});
    auto result = parse_bitmap(image);
    MDV_REQUIRE(result.ok());
    const auto& bm = result.value();
    MDV_REQUIRE_EQ(bm.total_bits, 10000u);
    MDV_REQUIRE_EQ(bm.set_bits, 4u);
    MDV_REQUIRE_EQ(bm.set_indices.size(), 4u);
    MDV_REQUIRE_EQ(bm.set_indices[0], 0u);
    MDV_REQUIRE_EQ(bm.set_indices[1], 7u);
    MDV_REQUIRE_EQ(bm.set_indices[2], 8u);
    MDV_REQUIRE_EQ(bm.set_indices[3], 9999u);
}

MDV_TEST(bitmap_v3_tail_bits_beyond_sync_size_flagged) {
    Bytes image = build_v3_bitmap(9, {8}); // byte 1 holds a stray high bit
    const std::size_t bit_byte = kBitmapSuperblockBytes + 1;
    image[bit_byte] = 0xff;
    auto result = parse_bitmap(image);
    MDV_REQUIRE(result.ok());
    bool found = false;
    for (const auto& issue : result.value().issues) {
        if (issue.message.find("beyond sync_size") != std::string::npos) {
            found = true;
        }
    }
    MDV_REQUIRE(found);
}

MDV_TEST(bitmap_v3_truncated_storage_flagged) {
    Bytes image = build_v3_bitmap(100000, {});
    image.resize(kBitmapSuperblockBytes + 4);
    auto result = parse_bitmap(image);
    MDV_REQUIRE(result.ok());
    bool truncated = false;
    for (const auto& issue : result.value().issues) {
        if (issue.code == MetaError::Truncated) truncated = true;
    }
    MDV_REQUIRE(truncated);
}

MDV_TEST(bitmap_v4_scans_counter_blocks) {
    Bytes image = build_v4_bitmap(2000, {0, 511, 512, 1999});
    auto result = parse_bitmap(image);
    MDV_REQUIRE(result.ok());
    const auto& bm = result.value();
    MDV_REQUIRE_EQ(bm.set_bits, 4u);
    MDV_REQUIRE_EQ(bm.set_indices.size(), 4u);
    MDV_REQUIRE_EQ(bm.set_indices.back(), 1999u);
}

MDV_TEST(bitmap_v4_escaping_pointer_is_index_error) {
    Bytes image = build_v4_bitmap(600, {1});
    // Point the first index slot at a block far beyond the image.
    put_u32(image, kV4BlockBytes + 8, 0xfffffff0u);
    auto result = parse_bitmap(image);
    MDV_REQUIRE(result.ok());
    bool found = false;
    for (const auto& issue : result.value().issues) {
        if (issue.code == MetaError::IndexOutOfBounds) found = true;
    }
    MDV_REQUIRE(found);
}

MDV_TEST(bitmap_v4_duplicate_pointer_is_overlap_conflict) {
    Bytes image = build_v4_bitmap(1200, {1, 600});
    // Both index slots alias block 2.
    put_u32(image, kV4BlockBytes + 8, 2u);
    put_u32(image, kV4BlockBytes + 12, 2u);
    auto result = parse_bitmap(image);
    MDV_REQUIRE(result.ok());
    bool found = false;
    for (const auto& issue : result.value().issues) {
        if (issue.code == MetaError::OverlapConflict) found = true;
    }
    MDV_REQUIRE(found);
}

MDV_TEST(bitmap_v4_reserved_pointer_rejected) {
    Bytes image = build_v4_bitmap(600, {1});
    put_u32(image, kV4BlockBytes + 8,
             static_cast<std::uint32_t>(kV4PointerBlock));
    auto result = parse_bitmap(image);
    MDV_REQUIRE(result.ok());
    bool found = false;
    for (const auto& issue : result.value().issues) {
        if (issue.code == MetaError::BadRange) found = true;
    }
    MDV_REQUIRE(found);
}

MDV_TEST(bitmap_uuid_mismatch_flagged) {
    Bytes image = build_v3_bitmap(64, {});
    std::array<std::uint8_t, 16> expected{};
    expected.fill(0x01);
    BitmapParseOptions options;
    options.expected_uuid = expected;
    auto result = parse_bitmap(image, options);
    MDV_REQUIRE(result.ok());
    bool found = false;
    for (const auto& issue : result.value().issues) {
        if (issue.message.find("UUID") != std::string::npos) found = true;
    }
    MDV_REQUIRE(found);
}

MDV_TEST(bitmap_bad_chunksize_flagged) {
    Bytes image = build_v3_bitmap(64, {});
    put_u32(image, kBmChunksize, 1000); // not a power of two
    auto result = parse_bitmap(image);
    MDV_REQUIRE(result.ok());
    bool found = false;
    for (const auto& issue : result.value().issues) {
        if (issue.code == MetaError::BadRange) found = true;
    }
    MDV_REQUIRE(found);
}
