#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "mdverify/badblocks.hpp"
#include "mdverify/bitmap.hpp"
#include "mdverify/superblock.hpp"
#include "mdverify/types.hpp"

namespace mdv {

// Everything the verifier needs to know about one component device. All
// buffers are borrowed (read-only); the library never takes ownership and
// never writes back to the component images.
struct MemberView {
    MemberView() = default;
    std::string name;
    ByteView superblock_image;
    // Optional: bad block log is otherwise extracted from the superblock.
    // Optional bitmap image (internal or external write-intent bitmap).
    ByteView bitmap_image;
    bool bitmap_present{false};
};

struct ParsedMember {
    std::string name;
    Superblock1 superblock;
    BadBlockLog bad_blocks;
    bool has_bitmap{false};
    BitmapInfo bitmap;
    std::vector<Issue> parse_issues;
};

struct ArrayReport {
    std::vector<ParsedMember> members;
    std::vector<Issue> issues;
    std::size_t member_count{0};
    std::size_t error_count{0};
    std::size_t warning_count{0};

    bool ok() const noexcept { return error_count == 0; }
};

namespace detail {

inline bool uuid_equal(const std::array<std::uint8_t, 16>& a,
                       const std::array<std::uint8_t, 16>& b) {
    for (std::size_t i = 0; i < 16; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

inline void collect_severity(ArrayReport& report, const Issue& issue) {
    if (issue.severity == Severity::Error) ++report.error_count;
    else if (issue.severity == Severity::Warning) ++report.warning_count;
    report.issues.push_back(issue);
}

inline std::string labeled(const std::string& member,
                           const std::string& message) {
    return member + ": " + message;
}

} // namespace detail

// Pure, allocation-bounded, thread-safe entry point. Calling the function
// concurrently on distinct ArrayReport outputs (or on const inputs shared
// read-only) involves no mutable global state and therefore no data race.
inline ArrayReport verify_array(std::span<const MemberView> members,
                                const SuperblockParseOptions& sb_options = {},
                                const BitmapParseOptions& bm_options = {}) {
    ArrayReport report;
    report.member_count = members.size();
    if (members.empty()) {
        detail::collect_severity(
            report,
            Issue{Severity::Error, MetaError::Truncated,
                  "no member devices supplied for verification"});
        return report;
    }

    // ---------------------------------------------------------------
    // Phase 1: parse every member independently. Parse failures never
    // abort verification of the remaining members.
    // ---------------------------------------------------------------
    for (const MemberView& view : members) {
        ParsedMember parsed;
        parsed.name = view.name.empty() ? "<unnamed>" : view.name;

        auto sb_result = parse_superblock_1(view.superblock_image, sb_options);
        if (!sb_result.ok()) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, sb_result.error().code,
                      detail::labeled(parsed.name,
                                      sb_result.error().message)});
            continue; // nothing else is safely addressable for this member
        }
        parsed.superblock = sb_result.value();
        for (const auto& issue : parsed.superblock.issues) {
            parsed.parse_issues.push_back(issue);
        }

        auto bblog_result =
            parse_bad_block_log(view.superblock_image, parsed.superblock);
        if (bblog_result.ok()) {
            parsed.bad_blocks = bblog_result.value();
            for (const auto& issue : parsed.bad_blocks.issues) {
                parsed.parse_issues.push_back(issue);
            }
        } else {
            detail::collect_severity(
                report,
                Issue{Severity::Error, bblog_result.error().code,
                      detail::labeled(parsed.name,
                                      bblog_result.error().message)});
        }

        parsed.has_bitmap = view.bitmap_present;
        if (view.bitmap_present) {
            BitmapParseOptions local = bm_options;
            if (local.expected_uuid.empty()) {
                local.expected_uuid =
                    std::span<const std::uint8_t>(parsed.superblock.set_uuid);
            }
            auto bm_result = parse_bitmap(view.bitmap_image, local);
            if (!bm_result.ok()) {
                detail::collect_severity(
                    report,
                    Issue{Severity::Error, bm_result.error().code,
                          detail::labeled(parsed.name,
                                          bm_result.error().message)});
                parsed.has_bitmap = false;
            } else {
                parsed.bitmap = bm_result.value();
                for (const auto& issue : parsed.bitmap.issues) {
                    parsed.parse_issues.push_back(issue);
                }
            }
        }

        for (const auto& issue : parsed.parse_issues) {
            Issue copy = issue;
            copy.message = detail::labeled(parsed.name, copy.message);
            detail::collect_severity(report, copy);
        }
        report.members.push_back(std::move(parsed));
    }

    if (report.members.empty()) return report;

    // ---------------------------------------------------------------
    // Phase 2: cross-member alignment. Member 0 defines the reference
    // geometry; every deviation is an explicit Issue, never an exception.
    // ---------------------------------------------------------------
    const ParsedMember& reference = report.members.front();
    const Superblock1& ref_sb = reference.superblock;

    for (std::size_t index = 1; index < report.members.size(); ++index) {
        const ParsedMember& member = report.members[index];
        const Superblock1& sb = member.superblock;
        const std::string& tag = member.name;

        if (!detail::uuid_equal(ref_sb.set_uuid, sb.set_uuid)) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::BadMagic,
                      detail::labeled(tag,
                                      "set_uuid does not match the reference "
                                      "member; disks belong to different arrays")});
        }
        if (sb.level != ref_sb.level) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::BadRange,
                      detail::labeled(tag, "raid level differs across members")});
        }
        if (sb.raid_disks != ref_sb.raid_disks) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::BadRange,
                      detail::labeled(tag,
                                      "raid_disks differs across members")});
        }
        if (sb.chunksize != ref_sb.chunksize) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::BadRange,
                      detail::labeled(tag,
                                      "chunksize differs across members")});
        }
        if (sb.size != ref_sb.size) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::BadRange,
                      detail::labeled(tag,
                                      "usable component size differs")});
        }
        if (sb.data_offset != ref_sb.data_offset) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::BadRange,
                      detail::labeled(tag,
                                      "data_offset differs across members")});
        }
        if (sb.layout != ref_sb.layout) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::BadRange,
                      detail::labeled(tag,
                                      "layout differs across members")});
        }
        if (sb.feature_map != ref_sb.feature_map) {
            detail::collect_severity(
                report,
                Issue{Severity::Warning, MetaError::UnsupportedFeature,
                      detail::labeled(tag,
                                      "feature_map differs across members")});
        }
        if (sb.max_dev != ref_sb.max_dev) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::IndexOutOfBounds,
                      detail::labeled(tag,
                                      "dev_roles slot count differs")});
        }
    }

    // Event counters: a healthy array only ever increments events, so a
    // smaller counter on any member marks an out-of-order / stale member.
    for (std::size_t index = 1; index < report.members.size(); ++index) {
        const ParsedMember& member = report.members[index];
        if (member.superblock.events < ref_sb.events) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::BadRange,
                      detail::labeled(member.name,
                                      "event counter is behind the reference "
                                      "member (out-of-order update)")});
        }
    }

    // Device identity: dev_number must identify a unique member and must sit
    // inside the declared role array.
    for (std::size_t index = 0; index < report.members.size(); ++index) {
        const ParsedMember& member = report.members[index];
        const Superblock1& sb = member.superblock;
        if (sb.dev_number >= sb.max_dev) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::IndexOutOfBounds,
                      detail::labeled(member.name,
                                      "dev_number is outside the dev_roles "
                                      "array bounds")});
        }
        for (std::size_t other = 0; other < index; ++other) {
            if (report.members[other].superblock.dev_number ==
                sb.dev_number) {
                detail::collect_severity(
                    report,
                    Issue{Severity::Error, MetaError::OverlapConflict,
                          detail::labeled(member.name,
                                          "duplicate dev_number across members")});
            }
        }
    }

    // Cross-member role map alignment: every slot must name the same role on
    // every member superblock (the role array is replicated).
    const std::size_t role_slots = reference.superblock.roles.size();
    for (const ParsedMember& member :
         std::span(report.members).subspan(1)) {
        if (member.superblock.roles.size() != role_slots) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::IndexOutOfBounds,
                      detail::labeled(member.name,
                                      "parsed role slot count differs")});
            continue;
        }
        for (std::size_t slot = 0; slot < role_slots; ++slot) {
            if (member.superblock.roles[slot].role !=
                reference.superblock.roles[slot].role) {
                detail::collect_severity(
                    report,
                    Issue{Severity::Error, MetaError::BadRange,
                          detail::labeled(member.name,
                                          "role map slot differs from the "
                                          "reference member")});
                break;
            }
        }
    }

    // Bad block lists: ranges are per-member coordinates, so overlap is only
    // meaningful within one list (already checked at parse time). Here we
    // additionally verify capacity consistency across the set.
    for (const ParsedMember& member : report.members) {
        const std::uint64_t extent =
            member.superblock.data_offset + member.superblock.size;
        for (const BadBlockRange& range : member.bad_blocks.ranges) {
            if (range.end_sector > extent) {
                detail::collect_severity(
                    report,
                    Issue{Severity::Error, MetaError::IndexOutOfBounds,
                          detail::labeled(member.name,
                                          "bad block range exceeds the "
                                          "component extent")});
            }
        }
    }

    // Bitmap alignment: members carrying bitmaps must agree on geometry and
    // on the marked-chunk set.
    const ParsedMember* bitmap_reference = nullptr;
    for (const ParsedMember& member : report.members) {
        if (!member.has_bitmap) continue;
        if (bitmap_reference == nullptr) {
            bitmap_reference = &member;
            continue;
        }
        const BitmapInfo& a = bitmap_reference->bitmap;
        const BitmapInfo& b = member.bitmap;
        if (a.chunksize_bytes != b.chunksize_bytes ||
            a.total_bits != b.total_bits) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::BadRange,
                      detail::labeled(member.name,
                                      "bitmap geometry differs across members")});
        }
        if (a.set_bits != b.set_bits ||
            a.set_indices != b.set_indices) {
            detail::collect_severity(
                report,
                Issue{Severity::Error, MetaError::OverlapConflict,
                      detail::labeled(member.name,
                                      "marked bitmap chunks differ across "
                                      "members; member state is not aligned")});
        }
        if (a.events != b.events) {
            detail::collect_severity(
                report,
                Issue{Severity::Warning, MetaError::BadRange,
                      detail::labeled(member.name,
                                      "bitmap event counters differ")});
        }
    }

    return report;
}

} // namespace mdv
