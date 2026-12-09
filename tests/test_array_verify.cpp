#include <cstdint>
#include <vector>

#include "mdverify/mdverify.hpp"
#include "test_framework.hpp"
#include "test_util.hpp"

using namespace mdv;
using namespace mdvtest;

namespace {

Bytes member_image(std::uint32_t dev_number, std::uint64_t events,
                   std::uint16_t role0, std::uint16_t role1) {
    SuperblockBuilder builder;
    put_u32(builder.buf, kSbDevNumber, dev_number);
    put_u64(builder.buf, kSbEvents, events);
    builder.set_role(0, role0).set_role(1, role1);
    builder.finalize_checksum();
    return builder.take();
}

bool report_has(const ArrayReport& report, MetaError code) {
    for (const auto& issue : report.issues) {
        if (issue.code == code) return true;
    }
    return false;
}

MemberView make_view(const char* name, const Bytes& sb,
                     const Bytes* bitmap = nullptr) {
    MemberView view;
    view.name = name;
    view.superblock_image = sb;
    if (bitmap != nullptr) {
        view.bitmap_image = *bitmap;
        view.bitmap_present = true;
    }
    return view;
}

} // namespace

MDV_TEST(array_consistent_pair_passes) {
    Bytes a = member_image(0, 100, 0, kRoleFaulty);
    Bytes b = member_image(1, 100, 0, kRoleFaulty);
    MemberView views[] = {make_view("sda", a), make_view("sdb", b)};
    ArrayReport report = verify_array(views);
    MDV_REQUIRE_EQ(report.member_count, 2u);
    MDV_REQUIRE_EQ(report.error_count, 0u);
    MDV_REQUIRE(report.ok());
}

MDV_TEST(array_uuid_mismatch_detected) {
    Bytes a = member_image(0, 100, 0, kRoleFaulty);
    Bytes b = member_image(1, 100, 0, kRoleFaulty);
    for (std::size_t i = kSbSetUuid; i < kSbSetUuid + 16; ++i) b[i] = 0x01;
    MemberView views[] = {make_view("sda", a), make_view("sdb", b)};
    ArrayReport report = verify_array(views);
    MDV_REQUIRE(report_has(report, MetaError::BadMagic));
}

MDV_TEST(array_out_of_order_events_detected) {
    Bytes a = member_image(0, 100, 0, kRoleFaulty);
    Bytes b = member_image(1, 80, 0, kRoleFaulty); // stale member
    MemberView views[] = {make_view("sda", a), make_view("sdb", b)};
    ArrayReport report = verify_array(views);
    bool found = false;
    for (const auto& issue : report.issues) {
        if (issue.message.find("out-of-order") != std::string::npos) {
            found = true;
        }
    }
    MDV_REQUIRE(found);
}

MDV_TEST(array_dev_number_out_of_bounds_detected) {
    SuperblockBuilder builder;
    put_u32(builder.buf, kSbDevNumber, 99); // max_dev = 4
    Bytes a = builder.finalize_checksum().take();
    Bytes b = member_image(1, 100, 0, kRoleFaulty);
    MemberView views[] = {make_view("sda", a), make_view("sdb", b)};
    ArrayReport report = verify_array(views);
    MDV_REQUIRE(report_has(report, MetaError::IndexOutOfBounds));
}

MDV_TEST(array_duplicate_dev_number_detected) {
    Bytes a = member_image(0, 100, 0, kRoleFaulty);
    Bytes b = member_image(0, 100, 0, kRoleFaulty); // duplicate identity
    MemberView views[] = {make_view("sda", a), make_view("sdb", b)};
    ArrayReport report = verify_array(views);
    MDV_REQUIRE(report_has(report, MetaError::OverlapConflict));
}

MDV_TEST(array_role_maps_must_align) {
    Bytes a = member_image(0, 100, 0, kRoleFaulty);
    Bytes b = member_image(1, 100, 1, kRoleFaulty); // different role slot
    MemberView views[] = {make_view("sda", a), make_view("sdb", b)};
    ArrayReport report = verify_array(views);
    bool found = false;
    for (const auto& issue : report.issues) {
        if (issue.message.find("role map slot") != std::string::npos) {
            found = true;
        }
    }
    MDV_REQUIRE(found);
}

MDV_TEST(array_geometry_divergence_detected) {
    Bytes a = member_image(0, 100, 0, kRoleFaulty);
    Bytes b = member_image(1, 100, 0, kRoleFaulty);
    put_u32(b, kSbChunksize, 1024); // diverging chunk geometry
    MemberView views[] = {make_view("sda", a), make_view("sdb", b)};
    ArrayReport report = verify_array(views);
    MDV_REQUIRE(report_has(report, MetaError::BadRange));
}

MDV_TEST(array_member_parse_failure_does_not_abort_others) {
    Bytes garbage(300, 0xff);
    Bytes good = member_image(0, 100, 0, kRoleFaulty);
    MemberView views[] = {make_view("bad", garbage),
                          make_view("good", good)};
    ArrayReport report = verify_array(views);
    MDV_REQUIRE_EQ(report.members.size(), 1u); // good member still parsed
    MDV_REQUIRE(report_has(report, MetaError::BadMagic));
}

MDV_TEST(array_bitmap_state_must_align) {
    Bytes a = member_image(0, 100, 0, kRoleFaulty);
    Bytes b = member_image(1, 100, 0, kRoleFaulty);
    Bytes bm_a = build_v3_bitmap(128, {3, 7});
    Bytes bm_b = build_v3_bitmap(128, {3, 9}); // different marked chunks
    MemberView views[] = {make_view("sda", a, &bm_a),
                          make_view("sdb", b, &bm_b)};
    ArrayReport report = verify_array(views);
    MDV_REQUIRE(report_has(report, MetaError::OverlapConflict));
}

MDV_TEST(array_bad_block_conflict_surfaces_in_report) {
    SuperblockBuilder builder;
    builder.enable_badblocks(1);
    builder.set_bad_entry(0, 16, 16);
    builder.set_bad_entry(1, 20, 8); // overlap
    builder.finalize_checksum();
    Bytes a = builder.take();
    Bytes b = member_image(1, 100, 0, kRoleFaulty);
    MemberView views[] = {make_view("sda", a), make_view("sdb", b)};
    ArrayReport report = verify_array(views);
    MDV_REQUIRE(report_has(report, MetaError::OverlapConflict));
}
