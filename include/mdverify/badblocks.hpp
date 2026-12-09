#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "mdverify/endian.hpp"
#include "mdverify/superblock.hpp"
#include "mdverify/types.hpp"

namespace mdv {

// One bad-block interval. start_sector / end_sector are component-device
// sector numbers (512B units); end_sector is exclusive. The on-disk log packs
// start into bits 0..30 and length (sectors) into bits 32..46 of an LE u64.
struct BadBlockRange {
    std::uint64_t start_sector{0};
    std::uint64_t end_sector{0}; // exclusive
    std::uint32_t raw_entry{0};  // low 32 bits of the packed LE word
    std::uint16_t slot_index{0}; // entry index inside the log
};

struct BadBlockLog {
    bool present{false};
    std::uint8_t size_slots{0};       // bblog_size: 128B slots reserved
    std::uint8_t offset_slots{0};     // bblog_offset: 4K units from sb start
    std::uint16_t claimed_entries{0}; // bblog_numentries
    std::size_t log_offset_bytes{0};
    std::size_t log_capacity_bytes{0};
    std::vector<BadBlockRange> ranges;
    std::vector<Issue> issues;
};

namespace detail {

// Overlap report for two half-open intervals [a, b) and [c, d).
struct RangeRelation {
    bool overlap{false};
    bool adjacent{false}; // b == c or d == a (legal)
    bool out_of_order{false};
};

inline RangeRelation classify_ranges(std::uint64_t a, std::uint64_t b,
                                     std::uint64_t c,
                                     std::uint64_t d) noexcept {
    RangeRelation r;
    if (a == c) {
        r.overlap = true;
        return r;
    }
    if (a < c) {
        r.out_of_order = false;
        if (b > c) r.overlap = true;
        if (b == c) r.adjacent = true;
    } else {
        r.out_of_order = true;
        if (d > a) r.overlap = true;
        if (d == a) r.adjacent = true;
    }
    return r;
}

} // namespace detail

// Validate a parsed bad block range against the component data extent.
// component_data_sectors is sb->size + sb->data_offset for the member; pass 0
// to skip the capacity check when the full member geometry is unknown.
inline IssueList validate_bad_block_range(const BadBlockRange& range,
                                          std::uint64_t
                                              component_data_sectors) {
    IssueList issues;
    if (range.end_sector <= range.start_sector) {
        issues.emplace_back(Severity::Error, MetaError::BadRange,
                            "bad block range has zero or negative length");
        return issues;
    }
    if (range.start_sector > kBadBlockMaxStart) {
        issues.emplace_back(Severity::Error, MetaError::IndexOutOfBounds,
                            "bad block start sector exceeds the 31-bit limit");
    }
    const std::uint64_t length = range.end_sector - range.start_sector;
    if (length > kBadBlockMaxLength) {
        issues.emplace_back(Severity::Error, MetaError::BadRange,
                            "bad block length exceeds the 16-bit limit");
    }
    if (component_data_sectors != 0 &&
        range.end_sector > component_data_sectors) {
        issues.emplace_back(Severity::Error, MetaError::IndexOutOfBounds,
                            "bad block range extends past the component data");
    }
    return issues;
}

// Parse the bad block log embedded in a superblock image. The image must be
// the same byte span handed to parse_superblock_1; the log is located via
// bblog_offset (4K units relative to the superblock start).
inline Result<BadBlockLog>
parse_bad_block_log(ByteView image, const Superblock1& sb) {
    BadBlockLog log;
    if ((sb.feature_map & kFeatureBadBlockLog) == 0) {
        return Result<BadBlockLog>::ok(std::move(log));
    }
    log.present = true;
    log.size_slots = sb.bblog_size;
    log.offset_slots = sb.bblog_offset;
    log.claimed_entries = sb.bblog_numentries;

    if (sb.bblog_size == 0) {
        log.issues.emplace_back(Severity::Error, MetaError::BadRange,
                                "bad block log feature set but size is zero");
        return Result<BadBlockLog>::ok(std::move(log));
    }

    const std::uint64_t offset64 =
        static_cast<std::uint64_t>(sb.bblog_offset)
        << 12; // 4K units -> bytes
    const std::uint64_t capacity64 =
        static_cast<std::uint64_t>(sb.bblog_size) * kBadBlockSlotBytes;
    if (offset64 > image.size() ||
        capacity64 > image.size() - offset64) {
        log.issues.emplace_back(Severity::Error, MetaError::Truncated,
                                "bad block log window escapes the image");
        return Result<BadBlockLog>::ok(std::move(log));
    }
    log.log_offset_bytes = static_cast<std::size_t>(offset64);
    log.log_capacity_bytes = static_cast<std::size_t>(capacity64);

    const std::uint32_t capacity_entries =
        static_cast<std::uint32_t>(sb.bblog_size)
        * kBadBlockEntriesPerSlot;
    std::uint32_t entries_to_walk = sb.bblog_numentries;
    if (entries_to_walk > capacity_entries) {
        log.issues.emplace_back(Severity::Error,
                                MetaError::IndexOutOfBounds,
                                "bblog_numentries exceeds the reserved slots");
        entries_to_walk = capacity_entries;
    }

    ByteReader reader(image);
    bool zero_terminated = false;
    for (std::uint32_t index = 0; index < entries_to_walk; ++index) {
        const std::size_t entry_offset =
            log.log_offset_bytes +
            static_cast<std::size_t>(index) * kBadBlockEntryBytes;
        std::uint64_t packed = 0;
        if (!reader.read_u64(entry_offset, packed)) {
            log.issues.emplace_back(Severity::Error, MetaError::Truncated,
                                    "bad block entry extends past the image");
            break;
        }
        if (packed == 0) {
            zero_terminated = true;
            break;
        }
        const std::uint32_t start =
            static_cast<std::uint32_t>(packed & 0xffffffffULL);
        const std::uint32_t length =
            static_cast<std::uint32_t>((packed >> 32) & 0x7fffULL);
        BadBlockRange range;
        range.raw_entry = start;
        range.slot_index = static_cast<std::uint16_t>(index);
        range.start_sector =
            static_cast<std::uint64_t>(start) << kBadBlockSectorShift;
        if (length == 0) {
            log.issues.emplace_back(
                Severity::Error, MetaError::BadRange,
                "bad block entry has zero length");
            range.end_sector = range.start_sector;
        } else if (range.start_sector >
                   (static_cast<std::uint64_t>(kBadBlockMaxStart)
                    << kBadBlockSectorShift)) {
            log.issues.emplace_back(
                Severity::Error, MetaError::IndexOutOfBounds,
                "bad block start exceeds the sector address limit");
            range.end_sector = range.start_sector + length;
        } else {
            range.end_sector = range.start_sector + length;
        }
        log.ranges.push_back(range);
    }

    if (zero_terminated &&
        log.ranges.size() != static_cast<std::size_t>(sb.bblog_numentries)) {
        log.issues.emplace_back(
            Severity::Warning, MetaError::BadRange,
            "bblog_numentries disagrees with the zero-terminated log");
    }

    // In-list ordering / overlap detection.
    for (std::size_t i = 1; i < log.ranges.size(); ++i) {
        const auto& prev = log.ranges[i - 1];
        const auto& cur = log.ranges[i];
        const auto rel = detail::classify_ranges(
            prev.start_sector, prev.end_sector,
            cur.start_sector, cur.end_sector);
        if (rel.overlap) {
            log.issues.emplace_back(
                Severity::Error, MetaError::OverlapConflict,
                "bad block log contains overlapping/duplicate ranges");
        } else if (rel.out_of_order) {
            log.issues.emplace_back(Severity::Error, MetaError::BadRange,
                                    "bad block log entries are not sorted");
        }
    }

    const std::uint64_t component_extent = sb.data_offset + sb.size;
    for (const auto& range : log.ranges) {
        auto range_issues =
            validate_bad_block_range(range, component_extent);
        for (auto& issue : range_issues) log.issues.push_back(std::move(issue));
    }

    return Result<BadBlockLog>::ok(std::move(log));
}

} // namespace mdv
