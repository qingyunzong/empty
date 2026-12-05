#include "dm_integrity/journal.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <utility>

#include "dm_integrity/checksum.hpp"
#include "dm_integrity/endian.hpp"
#include "dm_integrity/util.hpp"

namespace dm_integrity {

JournalRing::JournalRing(std::shared_ptr<IBlockDevice> device, LayoutGeometry geometry,
                         uint32_t tag_size, uint64_t initial_commit_id)
    : device_(std::move(device)),
      geometry_(std::move(geometry)),
      tag_size_(tag_size),
      next_commit_id_(initial_commit_id) {}

bool JournalRing::encode_segment(uint64_t commit_id, uint32_t flags,
                                 const std::vector<JournalEntry>& entries,
                                 std::vector<uint8_t>& out, std::string& error) const {
    if (entries.empty()) {
        error = "cannot encode empty segment";
        return false;
    }

    uint64_t total_length = kSegmentHeaderSize;
    for (const JournalEntry& entry : entries) {
        if (entry.tag.size() != static_cast<size_t>(tag_size_)) {
            error = "journal entry tag size does not match ring tag size";
            return false;
        }
        if (entry.data.size() != static_cast<size_t>(geometry_.config.sector_size)) {
            error = "journal entry data size does not match sector size";
            return false;
        }
        total_length += static_cast<uint64_t>(kEntryHeaderSize) + entry.tag.size() +
                        entry.data.size();
    }
    if (total_length > slot_bytes()) {
        error = "segment exceeds fixed slot capacity";
        return false;
    }
    if (total_length > UINT32_MAX) {
        error = "segment length exceeds u32";
        return false;
    }

    out.assign(static_cast<size_t>(total_length), 0);
    put_le32(out.data() + kShMagic, kSegmentMagic);
    put_le16(out.data() + kShVersion, kSegmentVersion);
    put_le16(out.data() + kShHeaderSize, static_cast<uint16_t>(kSegmentHeaderSize));
    put_le32(out.data() + kShFlags, flags);
    put_le64(out.data() + kShCommitId, commit_id);
    put_le32(out.data() + kShLength, static_cast<uint32_t>(total_length));
    put_le32(out.data() + kShEntryCount, static_cast<uint32_t>(entries.size()));

    size_t offset = kSegmentHeaderSize;
    for (const JournalEntry& entry : entries) {
        uint8_t* header = out.data() + offset;
        put_le64(header + kEhLogicalSector, entry.logical_sector);
        put_le32(header + kEhTagSize, static_cast<uint32_t>(entry.tag.size()));
        put_le32(header + kEhDataBytes, static_cast<uint32_t>(entry.data.size()));
        const uint32_t entry_length =
            kEntryHeaderSize + static_cast<uint32_t>(entry.tag.size()) +
            static_cast<uint32_t>(entry.data.size());
        put_le32(header + kEhEntryLength, entry_length);

        uint8_t* tag_dst = out.data() + offset + kEntryHeaderSize;
        std::memcpy(tag_dst, entry.tag.data(), entry.tag.size());
        uint8_t* data_dst = tag_dst + entry.tag.size();
        std::memcpy(data_dst, entry.data.data(), entry.data.size());
        offset += entry_length;
    }

    // Checksums are computed only after the entry payload is serialized.
    const uint32_t payload_crc =
        crc32c(out.data() + kSegmentHeaderSize, total_length - kSegmentHeaderSize);
    put_le32(out.data() + kShPayloadCrc, payload_crc);

    // The header CRC covers the whole 64-byte header (including the payload
    // CRC field) with the header CRC field itself zeroed.
    const uint32_t header_crc = crc32c(out.data(), kSegmentHeaderSize);
    put_le32(out.data() + kShHeaderCrc, header_crc);
    return true;
}

bool JournalRing::write_full_slot(uint32_t slot, const std::vector<uint8_t>& segment) {
    const uint64_t slot_byte_count = slot_bytes();
    std::vector<uint8_t> slot_image(static_cast<size_t>(slot_byte_count), 0);
    if (segment.size() > slot_image.size()) {
        return false;
    }
    std::memcpy(slot_image.data(), segment.data(), segment.size());
    return write_byte_range(*device_, geometry_.journal_slot_byte_offset(slot),
                            slot_image.data(), slot_image.size());
}

bool JournalRing::write_raw_slot(uint32_t slot, const uint8_t* bytes, size_t length,
                                 std::string& error) {
    if (slot >= slot_count()) {
        error = "journal slot index out of range";
        return false;
    }
    if (length > static_cast<size_t>(slot_bytes())) {
        error = "raw slot write exceeds slot capacity";
        return false;
    }
    if (!write_byte_range(*device_, geometry_.journal_slot_byte_offset(slot), bytes, length)) {
        error = "raw slot write failed";
        return false;
    }
    return true;
}

CommitOutcome JournalRing::commit(const std::vector<JournalEntry>& entries) {
    CommitOutcome outcome;
    if (entries.size() > geometry_.config.max_batch_sectors) {
        outcome.error = "commit batch exceeds max_batch_sectors";
        return outcome;
    }

    const uint64_t commit_id = next_commit_id_;
    next_commit_id_ = commit_id + 1u;  // unsigned 64-bit wrap is well defined
    const uint32_t slot =
        static_cast<uint32_t>(commit_id % static_cast<uint64_t>(slot_count()));

    std::vector<uint8_t> segment;
    std::string error;
    if (!encode_segment(commit_id, 0, entries, segment, error)) {
        outcome.error = error;
        return outcome;
    }
    if (!write_full_slot(slot, segment)) {
        outcome.error = "durable journal slot write failed";
        return outcome;
    }

    outcome.ok = true;
    outcome.commit_id = commit_id;
    outcome.slot = slot;
    outcome.segment_length = static_cast<uint32_t>(segment.size());
    return outcome;
}

bool JournalRing::write_segment_with_id(uint64_t commit_id,
                                        const std::vector<JournalEntry>& entries, uint32_t flags,
                                        std::string& error) {
    const uint32_t slot =
        static_cast<uint32_t>(commit_id % static_cast<uint64_t>(slot_count()));
    std::vector<uint8_t> segment;
    if (!encode_segment(commit_id, flags, entries, segment, error)) {
        return false;
    }
    return write_full_slot(slot, segment);
}

bool JournalRing::read_slot_header(uint32_t slot, uint8_t header[kSegmentHeaderSize],
                                    SlotDiagnostic& diagnostic) const {
    diagnostic.slot = slot;
    const uint64_t offset = geometry_.journal_slot_byte_offset(slot);
    if (!read_byte_range(*device_, offset, header, kSegmentHeaderSize)) {
        diagnostic.reason = SlotDiagnosticReason::IoError;
        diagnostic.detail = "header read failed";
        return false;
    }

    if (get_le32(header + kShMagic) != kSegmentMagic) {
        bool all_zero = true;
        for (size_t i = 0; i < kSegmentHeaderSize; ++i) {
            if (header[i] != 0) {
                all_zero = false;
                break;
            }
        }
        diagnostic.reason = all_zero ? SlotDiagnosticReason::Empty
                                     : SlotDiagnosticReason::BadMagic;
        diagnostic.detail = "missing segment magic";
        return false;
    }
    if (get_le16(header + kShVersion) != kSegmentVersion) {
        diagnostic.reason = SlotDiagnosticReason::BadVersion;
        diagnostic.detail = "unsupported segment version";
        diagnostic.commit_id = get_le64(header + kShCommitId);
        return false;
    }
    if (get_le16(header + kShHeaderSize) != static_cast<uint16_t>(kSegmentHeaderSize)) {
        diagnostic.reason = SlotDiagnosticReason::StructuralError;
        diagnostic.detail = "unexpected header size";
        return false;
    }

    uint8_t crc_buffer[kSegmentHeaderSize];
    std::memcpy(crc_buffer, header, kSegmentHeaderSize);
    put_le32(crc_buffer + kShHeaderCrc, 0);
    const uint32_t stored_crc = get_le32(header + kShHeaderCrc);
    const uint32_t computed_crc = crc32c(crc_buffer, kSegmentHeaderSize);
    if (stored_crc != computed_crc) {
        diagnostic.reason = SlotDiagnosticReason::BadHeaderCrc;
        diagnostic.detail = "header CRC mismatch (torn header or bit rot)";
        diagnostic.commit_id = get_le64(header + kShCommitId);
        return false;
    }
    return true;
}

bool JournalRing::parse_slot_segment(uint32_t slot,
                                     const uint8_t header[kSegmentHeaderSize],
                                     SegmentInfo& info, SlotDiagnostic& diagnostic) const {
    diagnostic.slot = slot;
    info.slot = slot;
    info.commit_id = get_le64(header + kShCommitId);
    info.flags = get_le32(header + kShFlags);
    info.segment_length = get_le32(header + kShLength);
    info.entry_count = get_le32(header + kShEntryCount);
    info.checkpointed = (info.flags & kFlagCheckpointed) != 0;
    diagnostic.commit_id = info.commit_id;

    if (info.segment_length < kSegmentHeaderSize ||
        static_cast<uint64_t>(info.segment_length) > slot_bytes()) {
        diagnostic.reason = SlotDiagnosticReason::LengthOutOfRange;
        diagnostic.detail = "segment length outside [header, slot]";
        return false;
    }

    std::vector<uint8_t> segment(static_cast<size_t>(info.segment_length));
    if (!read_byte_range(*device_, geometry_.journal_slot_byte_offset(slot), segment.data(),
                         segment.size())) {
        diagnostic.reason = SlotDiagnosticReason::IoError;
        diagnostic.detail = "segment body read failed";
        return false;
    }

    const uint32_t stored_payload_crc = get_le32(segment.data() + kShPayloadCrc);
    const uint32_t computed_payload_crc =
        crc32c(segment.data() + kSegmentHeaderSize,
               static_cast<size_t>(info.segment_length - kSegmentHeaderSize));
    if (stored_payload_crc != computed_payload_crc) {
        diagnostic.reason = SlotDiagnosticReason::BadPayloadCrc;
        diagnostic.detail = "payload CRC mismatch (half-committed/torn segment or bit rot)";
        return false;
    }

    size_t offset = kSegmentHeaderSize;
    for (uint32_t entry_index = 0; entry_index < info.entry_count; ++entry_index) {
        if (offset + kEntryHeaderSize > segment.size()) {
            diagnostic.reason = SlotDiagnosticReason::StructuralError;
            diagnostic.detail = "entry header truncated";
            return false;
        }
        const uint8_t* entry_header = segment.data() + offset;
        const uint64_t logical_sector = get_le64(entry_header + kEhLogicalSector);
        const uint32_t entry_tag_size = get_le32(entry_header + kEhTagSize);
        const uint32_t entry_data_bytes = get_le32(entry_header + kEhDataBytes);
        const uint32_t entry_length = get_le32(entry_header + kEhEntryLength);

        if (entry_tag_size != tag_size_ ||
            entry_data_bytes != geometry_.config.sector_size) {
            diagnostic.reason = SlotDiagnosticReason::StructuralError;
            diagnostic.detail = "entry geometry does not match ring configuration";
            return false;
        }
        if (entry_length != kEntryHeaderSize + entry_tag_size + entry_data_bytes) {
            diagnostic.reason = SlotDiagnosticReason::StructuralError;
            diagnostic.detail = "entry length inconsistent";
            return false;
        }
        if (offset + entry_length > segment.size()) {
            diagnostic.reason = SlotDiagnosticReason::StructuralError;
            diagnostic.detail = "entry extends past segment length";
            return false;
        }

        JournalEntry entry;
        entry.logical_sector = logical_sector;
        const size_t tag_offset = offset + kEntryHeaderSize;
        entry.tag.assign(segment.data() + tag_offset,
                         segment.data() + tag_offset + entry_tag_size);
        const size_t data_offset = tag_offset + entry_tag_size;
        entry.data.assign(segment.data() + data_offset,
                         segment.data() + data_offset + entry_data_bytes);
        info.entries.push_back(std::move(entry));
        offset += entry_length;
    }

    if (offset != segment.size()) {
        diagnostic.reason = SlotDiagnosticReason::StructuralError;
        diagnostic.detail = "trailing bytes after declared entries";
        return false;
    }
    return true;
}

RecoveryReport JournalRing::scan() const {
    RecoveryReport report;
    for (uint32_t slot = 0; slot < slot_count(); ++slot) {
        uint8_t header[kSegmentHeaderSize];
        SlotDiagnostic header_diagnostic;
        if (!read_slot_header(slot, header, header_diagnostic)) {
            if (header_diagnostic.reason == SlotDiagnosticReason::IoError) {
                report.ok = false;
                report.error = header_diagnostic.detail;
                report.invalid_slots.push_back(std::move(header_diagnostic));
                return report;
            }
            // Empty slots are normal ring free space; other failures are
            // recorded as truncated/invalid segments.
            if (header_diagnostic.reason != SlotDiagnosticReason::Empty) {
                report.invalid_slots.push_back(std::move(header_diagnostic));
            }
            continue;
        }

        SegmentInfo info;
        SlotDiagnostic body_diagnostic;
        if (!parse_slot_segment(slot, header, info, body_diagnostic)) {
            if (body_diagnostic.reason == SlotDiagnosticReason::IoError) {
                report.ok = false;
                report.error = body_diagnostic.detail;
                report.invalid_slots.push_back(std::move(body_diagnostic));
                return report;
            }
            report.invalid_slots.push_back(std::move(body_diagnostic));
            continue;
        }
        report.valid_segments.push_back(std::move(info));
    }
    return report;
}

bool JournalRing::mark_checkpointed(uint32_t slot, uint64_t expected_commit_id,
                                   std::string& error) {
    if (slot >= slot_count()) {
        error = "journal slot index out of range";
        return false;
    }
    uint8_t header[kSegmentHeaderSize];
    SlotDiagnostic diagnostic;
    if (!read_slot_header(slot, header, diagnostic)) {
        error = "cannot read valid segment header for checkpoint marking";
        return false;
    }
    if (get_le64(header + kShCommitId) != expected_commit_id) {
        error = "checkpoint marker commit id does not match slot segment";
        return false;
    }

    const uint32_t new_flags = get_le32(header + kShFlags) | kFlagCheckpointed;
    put_le32(header + kShFlags, new_flags);
    put_le32(header + kShHeaderCrc, 0);
    const uint32_t header_crc = crc32c(header, kSegmentHeaderSize);
    put_le32(header + kShHeaderCrc, header_crc);

    if (!write_byte_range(*device_, geometry_.journal_slot_byte_offset(slot), header,
                          kSegmentHeaderSize)) {
        error = "checkpoint header write failed";
        return false;
    }
    return true;
}

RecoveryReport JournalRing::recover(const JournalApplyFn& apply, bool only_uncheckpointed) {
    RecoveryReport report = scan();
    if (!report.ok) {
        return report;
    }

    // De-duplicate commit ids (a valid ring never contains two segments with
    // the same id in the same generation).
    std::unordered_map<uint64_t, size_t> id_to_index;
    std::vector<SegmentInfo> unique_segments;
    id_to_index.reserve(report.valid_segments.size() * 2u + 1u);
    for (SegmentInfo& segment : report.valid_segments) {
        const uint64_t id = segment.commit_id;
        if (id_to_index.find(id) != id_to_index.end()) {
            SlotDiagnostic duplicate;
            duplicate.slot = segment.slot;
            duplicate.reason = SlotDiagnosticReason::DuplicateCommit;
            duplicate.commit_id = id;
            duplicate.detail = "duplicate commit id across slots";
            report.invalid_slots.push_back(std::move(duplicate));
            continue;
        }
        id_to_index.emplace(id, unique_segments.size());
        unique_segments.push_back(std::move(segment));
    }
    report.valid_segments = std::move(unique_segments);

    // Build maximal chains of exact modular successor links (id -> id+1 mod
    // 2^64). A chain crossing UINT64_MAX -> 0 is flagged.
    for (const SegmentInfo& segment : report.valid_segments) {
        const uint64_t id = segment.commit_id;
        const uint64_t predecessor = id - 1u;  // wraps to UINT64_MAX for id == 0
        if (id_to_index.find(predecessor) != id_to_index.end()) {
            continue;  // not a chain root
        }

        CommitChain chain;
        uint64_t current = id;
        while (true) {
            chain.commit_ids.push_back(current);
            const uint64_t successor = current + 1u;  // unsigned wrap at 2^64
            if (current == UINT64_MAX && id_to_index.find(0) != id_to_index.end()) {
                chain.crosses_64bit_wrap = true;
            }
            auto next_it = id_to_index.find(successor);
            if (next_it == id_to_index.end()) {
                break;
            }
            current = successor;
        }
        report.chains.push_back(std::move(chain));
    }

    if (report.chains.empty()) {
        report.suggested_next_commit_id = next_commit_id_;
        return report;
    }

    // Select the active chain: the one with the newest head under wrap-aware
    // sequence comparison. In the integrated write path the in-flight commit
    // is always the newest head; older residue chains are excluded.
    size_t best_chain = 0;
    for (size_t chain_index = 1; chain_index < report.chains.size(); ++chain_index) {
        const uint64_t candidate_head = report.chains[chain_index].commit_ids.back();
        const uint64_t best_head = report.chains[best_chain].commit_ids.back();
        if (commit_id_is_newer(candidate_head, best_head)) {
            best_chain = chain_index;
        }
    }

    report.selected_chain_ids = report.chains[best_chain].commit_ids;
    report.suggested_next_commit_id = report.selected_chain_ids.back() + 1u;
    next_commit_id_ = report.suggested_next_commit_id;

    for (uint64_t commit_id : report.selected_chain_ids) {
        SegmentInfo& segment = report.valid_segments[id_to_index.at(commit_id)];
        if (only_uncheckpointed && segment.checkpointed) {
            continue;
        }

        if (apply) {
            for (const JournalEntry& entry : segment.entries) {
                if (!apply(entry)) {
                    report.ok = false;
                    report.error = "replay apply callback failed at commit " +
                                   to_string_u64(commit_id);
                    return report;
                }
            }
        }

        std::string mark_error;
        if (!mark_checkpointed(segment.slot, commit_id, mark_error)) {
            report.ok = false;
            report.error = mark_error;
            return report;
        }
        report.replayed_commit_ids.push_back(commit_id);
    }

    return report;
}

}  // namespace dm_integrity
