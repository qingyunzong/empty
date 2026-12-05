#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "dm_integrity/block_device.hpp"
#include "dm_integrity/layout.hpp"

namespace dm_integrity {

// One committed sector write carried inside a journal segment. The segment
// stores BOTH the new tag and the new data sector so replay is a complete
// write-ahead application (idempotent).
struct JournalEntry {
    uint64_t logical_sector = 0;
    std::vector<uint8_t> tag;    // geometry.config.tag_size bytes
    std::vector<uint8_t> data;   // geometry.config.sector_size bytes
};

// On-disk segment header, 64 bytes, little-endian, byte-packed via accessors.
//
//   offset  size  field
//   0       4     magic = kSegmentMagic ('D','M','J','S' on disk)
//   4       2     version = kSegmentVersion
//   6       2     header_size = kSegmentHeaderSize (64)
//   8       4     flags (bit 0 = kFlagCheckpointed)
//   12      4     header_crc32c over bytes [0,64) with this field zeroed
//   16      8     commit_id (monotonic u64, wraps modulo 2^64)
//   24      4     segment_length (header + entries, bytes)
//   28      4     entry_count
//   32      4     payload_crc32c over bytes [64, segment_length)
//   36      28    reserved (zero)

constexpr uint32_t kSegmentMagic = 0x534A4D44u;  // LE bytes 44 4D 4A 53 = "DMJS"
constexpr uint16_t kSegmentVersion = 1;
constexpr uint32_t kSegmentHeaderSize = kJournalSegmentHeaderSize;
constexpr uint32_t kEntryHeaderSize = kJournalEntryHeaderSize;
constexpr uint32_t kFlagCheckpointed = 0x00000001u;

constexpr size_t kShMagic = 0;
constexpr size_t kShVersion = 4;
constexpr size_t kShHeaderSize = 6;
constexpr size_t kShFlags = 8;
constexpr size_t kShHeaderCrc = 12;
constexpr size_t kShCommitId = 16;
constexpr size_t kShLength = 24;
constexpr size_t kShEntryCount = 28;
constexpr size_t kShPayloadCrc = 32;

constexpr size_t kEhLogicalSector = 0;
constexpr size_t kEhTagSize = 8;
constexpr size_t kEhDataBytes = 12;
constexpr size_t kEhEntryLength = 16;
constexpr size_t kEhReserved = 20;

enum class SlotDiagnosticReason {
    Empty,              // slot never written / all zero
    BadMagic,           // unrecognised header magic
    BadVersion,         // unsupported segment version
    BadHeaderCrc,       // header torn or corrupted
    BadPayloadCrc,      // payload torn / bit-rot / half-committed
    LengthOutOfRange,   // declared length does not fit the slot
    StructuralError,    // entries do not parse / geometry mismatch
    DuplicateCommit,    // two valid slots carry the same commit id
    IoError,            // backing device read failed
};

struct SlotDiagnostic {
    uint32_t slot = 0;
    SlotDiagnosticReason reason = SlotDiagnosticReason::Empty;
    uint64_t commit_id = 0;
    std::string detail;
};

struct SegmentInfo {
    uint32_t slot = 0;
    uint64_t commit_id = 0;
    uint32_t flags = 0;
    uint32_t segment_length = 0;
    uint32_t entry_count = 0;
    bool checkpointed = false;
    std::vector<JournalEntry> entries;
};

struct CommitChain {
    std::vector<uint64_t> commit_ids;  // root (oldest) -> head (newest)
    bool crosses_64bit_wrap = false;
};

struct RecoveryReport {
    bool ok = true;
    std::string error;

    std::vector<SlotDiagnostic> invalid_slots;
    std::vector<SegmentInfo> valid_segments;
    std::vector<CommitChain> chains;
    std::vector<uint64_t> selected_chain_ids;
    std::vector<uint64_t> replayed_commit_ids;
    uint64_t suggested_next_commit_id = 1;
};

using JournalApplyFn = std::function<bool(const JournalEntry& entry)>;

struct CommitOutcome {
    bool ok = false;
    uint64_t commit_id = 0;
    uint32_t slot = 0;
    uint32_t segment_length = 0;
    std::string error;
};

// Fixed-slot circular journal. Slot `s` (0 <= s < journal_slots) occupies a
// fixed byte region and holds at most one segment; commit id `id` is placed at
// slot `id % journal_slots`, so ring wrap is deterministic and overwrite is
// just a full-slot replacement.
class JournalRing {
public:
    JournalRing(std::shared_ptr<IBlockDevice> device, LayoutGeometry geometry,
                uint32_t tag_size, uint64_t initial_commit_id = 1);

    const LayoutGeometry& geometry() const { return geometry_; }
    uint32_t tag_size() const { return tag_size_; }
    uint32_t slot_count() const { return geometry_.journal_slot_count(); }
    uint64_t slot_bytes() const { return geometry_.journal_slot_bytes(); }

    uint64_t next_commit_id() const { return next_commit_id_; }
    void set_next_commit_id(uint64_t id) { next_commit_id_ = id; }

    // Assigns the next monotonic commit id (unsigned wrap is well defined),
    // encodes the segment and durably writes the whole slot.
    CommitOutcome commit(const std::vector<JournalEntry>& entries);

    // Writes a segment carrying an explicit commit id at its canonical slot
    // (id % slot_count). Intended for tooling and adversarial recovery tests.
    bool write_segment_with_id(uint64_t commit_id, const std::vector<JournalEntry>& entries,
                               uint32_t flags, std::string& error);

    // Writes pre-encoded segment bytes at an explicit slot. `length` may be
    // smaller than the slot (used to simulate a torn/partial sector write).
    bool write_raw_slot(uint32_t slot, const uint8_t* bytes, size_t length,
                        std::string& error);

    // Marks a successfully checkpointed segment (header flag + header CRC).
    bool mark_checkpointed(uint32_t slot, uint64_t expected_commit_id, std::string& error);

    // Scans every slot and classifies it. Never applies anything.
    RecoveryReport scan() const;

    // Strict recovery: validate all slots, build wrap-aware contiguous commit
    // chains, select the active (newest-head) chain and apply its eligible
    // segments in root->head order. Torn/invalid slots are truncated
    // (reported) and never replayed.
    //
    // only_uncheckpointed=true (device recovery): apply only segments whose
    // checkpoint flag is clear, then set the flag after successful apply.
    // only_uncheckpointed=false: apply every segment of the selected chain
    // (idempotent) — used by tests and explicit replay tooling.
    RecoveryReport recover(const JournalApplyFn& apply, bool only_uncheckpointed = true);

    // Encodes a segment (exposed for tests/tooling that craft on-media images).
    bool encode_segment(uint64_t commit_id, uint32_t flags,
                        const std::vector<JournalEntry>& entries,
                        std::vector<uint8_t>& out, std::string& error) const;

private:
    bool read_slot_header(uint32_t slot, uint8_t header[kSegmentHeaderSize],
                         SlotDiagnostic& diagnostic) const;
    bool parse_slot_segment(uint32_t slot, const uint8_t header[kSegmentHeaderSize],
                           SegmentInfo& info, SlotDiagnostic& diagnostic) const;
    bool write_full_slot(uint32_t slot, const std::vector<uint8_t>& segment);

    std::shared_ptr<IBlockDevice> device_;
    LayoutGeometry geometry_;
    uint32_t tag_size_;
    uint64_t next_commit_id_;
};

// Wrap-aware "is `after` newer than `before`" sequence comparison using the
// RFC-1982 half-space rule. Valid when the two ids are within 2^63 of each
// other in commit sequence, which holds for every real ring window.
inline bool commit_id_is_newer(uint64_t after, uint64_t before) {
    return static_cast<int64_t>(after - before) > 0;
}

}  // namespace dm_integrity
