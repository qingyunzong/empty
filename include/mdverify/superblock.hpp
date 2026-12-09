#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "mdverify/crc32.hpp"
#include "mdverify/endian.hpp"
#include "mdverify/types.hpp"

namespace mdv {

// Parsed representation of struct mdp_superblock_1 (Linux MD v1.x).
// Offsets are the kernel ABI offsets; every field is read via ByteReader.

struct DevRoleSlot {
    std::uint32_t slot{0};        // index inside dev_roles[]
    std::uint32_t raw_value{0};   // full little-endian u32 on disk
    std::uint16_t role{0};        // low 16 bits (kernel ABI)
    bool is_special{false};       // faulty/spare/replacement
    bool is_data_role{false};     // 0 <= role < raid_disks
};

struct Superblock1 {
    std::uint32_t magic{0};              // 0
    std::uint32_t major_version{0};      // 4
    std::uint32_t feature_map{0};        // 8
    std::uint32_t pad0{0};               // 12
    std::uint64_t events{0};             // 16
    std::uint64_t data_offset{0};        // 24
    std::uint32_t new_level{0};          // 32
    std::uint8_t layout{0};              // 36
    std::uint8_t raid_disks_u8{0};       // 37
    std::uint16_t pad1{0};               // 38
    std::uint64_t size{0};               // 40 (usable sectors per member)
    std::uint32_t chunksize{0};          // 48
    std::uint32_t raid_disks{0};         // 52
    std::int32_t level{0};               // 56
    std::uint8_t layout_version{0};      // 60
    std::uint8_t in_slot{0};             // 61
    std::uint16_t pad2{0};               // 62
    std::uint32_t dev_number{0};         // 64
    std::uint32_t max_dev{0};            // 68 (role slot count on disk)
    std::uint32_t sb_csum{0};            // 72
    std::uint32_t max_dev_deprecated{0}; // 76
    std::array<std::uint8_t, 16> set_uuid{};   // 80
    std::array<std::uint8_t, 16> set_name{};   // 96
    std::array<std::uint8_t, 16> dev_uuid{};   // 112
    std::uint64_t recovery_offset{0};    // 128
    std::uint32_t dev_number2{0};        // 136
    std::uint32_t cnt_corrected_read{0}; // 140
    std::uint8_t bblog_size{0};          // 144 (128-byte slots)
    std::uint8_t bblog_offset{0};        // 145 (4K superblock units)
    std::uint16_t bblog_numentries{0};   // 146
    std::uint32_t bblog_reserved{0};     // 148
    std::uint32_t events_hi{0};          // 152 (64-bit events high word)
    std::array<std::uint8_t, 60> tail_pad{};   // 156..216

    std::vector<DevRoleSlot> roles;

    bool checksum_verified{false};
    bool checksum_checked{false};
    std::uint32_t computed_csum{0};
    std::size_t checksum_covered_bytes{0};
    std::size_t available_bytes{0};
    bool max_dev_capped{false};
    std::vector<Issue> issues;
};

struct SuperblockParseOptions {
    std::uint32_t max_role_slots = kMaxDevSlots;
};

// On-disk field offsets.
inline constexpr std::size_t kSbMagic = 0;
inline constexpr std::size_t kSbMajor = 4;
inline constexpr std::size_t kSbFeature = 8;
inline constexpr std::size_t kSbEvents = 16;
inline constexpr std::size_t kSbDataOffset = 24;
inline constexpr std::size_t kSbNewLevel = 32;
inline constexpr std::size_t kSbLayout = 36;
inline constexpr std::size_t kSbRaidDisksU8 = 37;
inline constexpr std::size_t kSbSize = 40;
inline constexpr std::size_t kSbChunksize = 48;
inline constexpr std::size_t kSbRaidDisks = 52;
inline constexpr std::size_t kSbLevel = 56;
inline constexpr std::size_t kSbLayoutVersion = 60;
inline constexpr std::size_t kSbInSlot = 61;
inline constexpr std::size_t kSbDevNumber = 64;
inline constexpr std::size_t kSbMaxDev = 68;
inline constexpr std::size_t kSbCsum = 72;
inline constexpr std::size_t kSbMaxDevOld = 76;
inline constexpr std::size_t kSbSetUuid = 80;
inline constexpr std::size_t kSbSetName = 96;
inline constexpr std::size_t kSbDevUuid = 112;
inline constexpr std::size_t kSbRecoveryOffset = 128;
inline constexpr std::size_t kSbDevNumber2 = 136;
inline constexpr std::size_t kSbCntCorrectedRead = 140;
inline constexpr std::size_t kSbBblogSize = 144;
inline constexpr std::size_t kSbBblogOffset = 145;
inline constexpr std::size_t kSbBblogNumEntries = 146;
inline constexpr std::size_t kSbEventsHi = 152;
inline constexpr std::size_t kSbDevRoles = 216;

// Checksum length: offsetof(dev_roles) + 8 * max_dev, guarded against
// overflow. The kernel covers exactly this region with sb_csum treated as 0.
inline bool superblock_checksum_length(std::uint32_t max_dev,
                                       std::size_t& length) noexcept {
    if (max_dev > kMaxDevSlots) return false;
    const std::uint64_t role_bytes =
        static_cast<std::uint64_t>(max_dev) * kDevRoleEntryBytes;
    const std::uint64_t total =
        static_cast<std::uint64_t>(kSuperblockFixedBytes) + role_bytes;
    if (total > static_cast<std::uint64_t>(kMaxSuperblockBytes)) return false;
    length = static_cast<std::size_t>(total);
    return true;
}

inline Result<std::uint32_t>
compute_superblock_checksum(ByteView image, std::uint32_t max_dev) noexcept {
    std::size_t length = 0;
    if (!superblock_checksum_length(max_dev, length)) {
        return Result<std::uint32_t>::fail(
            MetaError::Overflow, "checksum length arithmetic overflow");
    }
    if (image.size() < length) {
        return Result<std::uint32_t>::fail(
            MetaError::Truncated,
            "image shorter than the checksum-covered region");
    }
    Crc32 crc;
    crc.update(image.subspan(0, kSbCsum));
    const std::size_t after_csum = kSbCsum + sizeof(std::uint32_t);
    if (length > after_csum) {
        crc.update(image.subspan(after_csum, length - after_csum));
    }
    return Result<std::uint32_t>::ok(crc.state());
}

namespace detail {

inline void add_issue(std::vector<Issue>& issues, Severity sev,
                      MetaError code, std::string msg) {
    issues.emplace_back(sev, code, std::move(msg));
}

inline bool read_array16(ByteReader& reader, std::size_t offset,
                         std::array<std::uint8_t, 16>& dst) {
    std::span<const std::uint8_t> bytes;
    if (!reader.read_bytes(offset, 16, bytes)) return false;
    for (std::size_t i = 0; i < 16; ++i) dst[i] = bytes[i];
    return true;
}

} // namespace detail

// Parse a raw MD v1.x superblock image. All accesses stay inside the span.
// Hard structural failures return an error; malformed-but-bounded fields are
// recorded in Superblock1::issues so cross-member analysis can still proceed.
inline Result<Superblock1>
parse_superblock_1(ByteView image,
                   const SuperblockParseOptions& options = {}) {
    if (image.size() < kSuperblockFixedBytes) {
        return Result<Superblock1>::fail(
            MetaError::Truncated,
            "image smaller than the 216-byte fixed superblock header");
    }

    ByteReader reader(image);
    Superblock1 sb;
    sb.available_bytes = image.size();

    std::uint32_t magic = 0;
    if (!reader.read_u32(kSbMagic, magic)) {
        return Result<Superblock1>::fail(MetaError::Truncated,
                                         "cannot read magic");
    }
    if (magic != kMdSuperblockMagic) {
        return Result<Superblock1>::fail(
            MetaError::BadMagic,
            "mdp_superblock_1 magic 0xa92b4efc not found");
    }
    sb.magic = magic;

    reader.read_u32(kSbMajor, sb.major_version);
    if (sb.major_version != kMdMinorVersion0 &&
        sb.major_version != kMdMinorVersion1 &&
        sb.major_version != kMdMinorVersion2) {
        detail::add_issue(sb.issues, Severity::Error,
                          MetaError::UnsupportedVersion,
                          "unknown minor superblock version");
    }

    reader.read_u32(kSbFeature, sb.feature_map);
    reader.read_u32(12, sb.pad0);
    reader.read_u64(kSbEvents, sb.events);
    reader.read_u64(kSbDataOffset, sb.data_offset);
    reader.read_u32(kSbNewLevel, sb.new_level);
    reader.read_u8(kSbLayout, sb.layout);
    reader.read_u8(kSbRaidDisksU8, sb.raid_disks_u8);
    reader.read_u16(38, sb.pad1);
    reader.read_u64(kSbSize, sb.size);
    reader.read_u32(kSbChunksize, sb.chunksize);
    reader.read_u32(kSbRaidDisks, sb.raid_disks);
    std::uint32_t level_u32 = 0;
    reader.read_u32(kSbLevel, level_u32);
    sb.level = static_cast<std::int32_t>(level_u32);
    reader.read_u8(kSbLayoutVersion, sb.layout_version);
    reader.read_u8(kSbInSlot, sb.in_slot);
    reader.read_u16(62, sb.pad2);
    reader.read_u32(kSbDevNumber, sb.dev_number);
    reader.read_u32(kSbMaxDev, sb.max_dev);
    reader.read_u32(kSbCsum, sb.sb_csum);
    reader.read_u32(kSbMaxDevOld, sb.max_dev_deprecated);
    detail::read_array16(reader, kSbSetUuid, sb.set_uuid);
    detail::read_array16(reader, kSbSetName, sb.set_name);
    detail::read_array16(reader, kSbDevUuid, sb.dev_uuid);
    reader.read_u64(kSbRecoveryOffset, sb.recovery_offset);
    reader.read_u32(kSbDevNumber2, sb.dev_number2);
    reader.read_u32(kSbCntCorrectedRead, sb.cnt_corrected_read);
    reader.read_u8(kSbBblogSize, sb.bblog_size);
    reader.read_u8(kSbBblogOffset, sb.bblog_offset);
    reader.read_u16(kSbBblogNumEntries, sb.bblog_numentries);
    reader.read_u32(148, sb.bblog_reserved);
    reader.read_u32(kSbEventsHi, sb.events_hi);
    for (std::size_t i = 0; i < sb.tail_pad.size(); ++i) {
        reader.read_u8(156 + i, sb.tail_pad[i]);
    }

    if ((sb.feature_map & ~kFeatureKnownMask) != 0) {
        detail::add_issue(sb.issues, Severity::Warning,
                          MetaError::UnsupportedFeature,
                          "unknown feature_map bits set");
    }

    // Modern kernels mirror the high 32 bits of the 64-bit event counter at
    // offset 152; disagreement indicates torn / out-of-order metadata.
    if (sb.events_hi != 0 &&
        sb.events_hi != static_cast<std::uint32_t>(sb.events >> 32)) {
        detail::add_issue(sb.issues, Severity::Error, MetaError::BadRange,
                          "events_hi disagrees with the legacy event pair");
    }

    if (sb.raid_disks_u8 != (sb.raid_disks & 0xffu)) {
        detail::add_issue(sb.issues, Severity::Warning, MetaError::BadRange,
                          "raid_disks byte disagrees with raid_disks word");
    }
    if (sb.raid_disks == 0) {
        detail::add_issue(sb.issues, Severity::Error, MetaError::BadRange,
                          "raid_disks is zero");
    }

    // ---------------------------------------------------------------
    // dev_roles[]: each slot index is validated against the cap and the
    // image bounds before any address is computed from it.
    // ---------------------------------------------------------------
    const std::uint32_t effective_cap =
        options.max_role_slots > kMaxDevSlots ? kMaxDevSlots
                                              : options.max_role_slots;
    std::uint32_t slots_to_walk = sb.max_dev;
    if (slots_to_walk > effective_cap) {
        slots_to_walk = effective_cap;
        sb.max_dev_capped = true;
        detail::add_issue(
            sb.issues, Severity::Error, MetaError::AllocationLimit,
            "max_dev exceeds the safety cap; remaining slots not walked");
    }

    if (slots_to_walk > 0) {
        sb.roles.reserve(static_cast<std::size_t>(slots_to_walk));
    }
    for (std::uint32_t slot = 0; slot < slots_to_walk; ++slot) {
        const std::size_t entry_offset =
            kSbDevRoles +
            static_cast<std::size_t>(slot) * kDevRoleEntryBytes;
        std::uint32_t raw = 0;
        if (!reader.read_u32(entry_offset, raw)) {
            detail::add_issue(
                sb.issues, Severity::Error, MetaError::Truncated,
                "dev_roles slot extends past the supplied image");
            break;
        }
        DevRoleSlot parsed;
        parsed.slot = slot;
        parsed.raw_value = raw;
        parsed.role = static_cast<std::uint16_t>(raw & 0xffffu);
        parsed.is_special = parsed.role == kRoleFaulty ||
                            parsed.role == kRoleSpare ||
                            parsed.role == kRoleReplacement;
        parsed.is_data_role =
            !parsed.is_special && sb.raid_disks != 0 &&
            static_cast<std::uint32_t>(parsed.role) < sb.raid_disks;
        if (!parsed.is_special && !parsed.is_data_role) {
            detail::add_issue(
                sb.issues, Severity::Error, MetaError::IndexOutOfBounds,
                "dev_roles slot carries a role index >= raid_disks");
        }
        sb.roles.push_back(parsed);
    }

    // Checksum: only evaluated when the whole covered region is present and
    // max_dev was not capped (otherwise coverage differs from the writer's).
    std::size_t csum_length = 0;
    if (!superblock_checksum_length(sb.max_dev, csum_length)) {
        detail::add_issue(sb.issues, Severity::Error, MetaError::Overflow,
                          "checksum region length overflow");
    } else if (sb.max_dev_capped) {
        detail::add_issue(sb.issues, Severity::Warning,
                          MetaError::AllocationLimit,
                          "checksum skipped: max_dev was capped");
    } else if (image.size() < csum_length) {
        detail::add_issue(sb.issues, Severity::Error, MetaError::Truncated,
                          "checksum region extends past the supplied image");
    } else {
        auto computed = compute_superblock_checksum(image, sb.max_dev);
        if (computed.ok()) {
            sb.checksum_checked = true;
            sb.computed_csum = computed.value();
            sb.checksum_covered_bytes = csum_length;
            sb.checksum_verified = sb.computed_csum == sb.sb_csum;
            if (!sb.checksum_verified) {
                detail::add_issue(sb.issues, Severity::Error,
                                  MetaError::ChecksumMismatch,
                                  "sb_csum does not match CRC32 of the image");
            }
        }
    }

    return Result<Superblock1>::ok(std::move(sb));
}

} // namespace mdv
