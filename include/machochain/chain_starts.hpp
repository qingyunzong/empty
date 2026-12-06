#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "machochain/chain_format.hpp"
#include "machochain/image.hpp"
#include "machochain/span.hpp"

namespace machochain {

// One imported symbol record (dyld_chained_import[_addend][64]).
struct ImportRecord {
    std::string name;
    uint16_t libOrdinal = 0;
    bool weakImport = false;
    uint64_t addend = 0; // out-of-line addend from import format 2/3
};

// A single fixup site planned by the linker. The site lives at byte
// offsetInPage inside page pageIndex of the referenced image segment; the
// chain `next` links are derived automatically by laying sites out in
// ascending slot order within each page.
struct ChainSitePlan {
    uint32_t pageIndex = 0;
    uint32_t offsetInPage = 0;

    bool bind = false;

    // Rebase (bind == false):
    //   Ptr64       -> link-time VM address
    //   Ptr64Offset -> image-base relative 44-bit offset
    uint64_t target = 0;

    // Bind (bind == true):
    uint32_t ordinal = 0; // index into ChainFixupsModel::imports
    uint8_t addend = 0;   // 8-bit pointer-local addend
};

// Per-segment chain plan. imageSegmentIndex selects the MemoryImage segment
// and the matching entry in dyld_chained_starts_in_image::seg_info_offset.
struct SegmentChainPlan {
    uint32_t imageSegmentIndex = 0;
    ChainPtrFormat format = ChainPtrFormat::Ptr64;
    uint32_t pageSize = 0x1000u;
    uint64_t segmentOffset = 0; // wire segment_offset field
    uint32_t maxValidPointer = 0;

    // Total number of pages covered by page_start[]. When zero it is derived
    // as max(pageIndex)+1, which cannot represent trailing empty pages.
    uint32_t pageCount = 0;

    std::vector<ChainSitePlan> sites;
};

// High-level chained-fixups description used by the linker-side writer.
struct ChainFixupsModel {
    uint32_t fixupsVersion = 0;
    uint32_t importsFormat = 1; // 1 = dyld_chained_import, 2/3 = addend records
    uint32_t symbolsFormat = 0; // 0 = plain NUL-terminated string pool
    std::vector<ImportRecord> imports;
    std::vector<SegmentChainPlan> segments;
};

// Parsed dyld_chained_starts_in_segment (one per image segment index;
// present == false when seg_info_offset[i] == 0).
struct ParsedChainSegment {
    bool present = false;
    ChainPtrFormat format = ChainPtrFormat::None;
    uint32_t pageSize = 0;
    uint64_t segmentOffset = 0;
    uint32_t maxValidPointer = 0;
    uint16_t pageCount = 0;
    std::vector<uint16_t> pageStarts; // raw page_start[] values
    std::vector<uint16_t> chainStarts; // trailing MULTI overflow list (if any)
    uint32_t structSize = 0;
};

// Fully parsed LC_DYLD_CHAINED_FIXUPS payload.
struct ChainBlob {
    uint32_t fixupsVersion = 0;
    uint32_t startsOffset = 0;
    uint32_t importsOffset = 0;
    uint32_t symbolsOffset = 0;
    uint32_t importsCount = 0;
    uint32_t importsFormat = 1;
    uint32_t symbolsFormat = 0;
    std::vector<ImportRecord> imports;
    // Indexed by image segment index (dyld_chained_starts_in_image order).
    std::vector<ParsedChainSegment> segments;
};

// Result of laying one segment's sites into per-page linked chains.
struct LaidPageChain {
    uint32_t pageIndex = 0;
    std::vector<const ChainSitePlan*> sites; // ascending slot order
    std::vector<uint16_t> nextFields;       // one 12-bit next per site
    uint16_t firstStartOffset = 0;
};

// Groups and sorts a segment's sites by (page, offset), validates ranges and
// computes the 12-bit `next` field for every site. Throws Error on invalid
// placement or unlinkable jumps.
std::vector<LaidPageChain> layOutSegment(const SegmentChainPlan& plan);

// Computes the raw page_start[] array for a segment plan (START_NONE for
// pages without sites). pageCount overrides the derived count when nonzero.
std::vector<uint16_t> computePageStarts(const SegmentChainPlan& plan);

// Linker step: packs every planned site word (with chain links) and writes
// it in place into the matching MemoryImage segment slots.
void encodeChainedSites(MemoryImage& image, const ChainFixupsModel& model);

// Serializes the complete LC_DYLD_CHAINED_FIXUPS payload:
// dyld_chained_fixups_header + dyld_chained_starts_in_image + per-segment
// dyld_chained_starts_in_segment + import table + symbol string pool.
std::vector<uint8_t> writeChainFixupsBlob(const ChainFixupsModel& model);

// Strictly parses and validates a chained-fixups payload. All container
// offsets and record ranges are bounds-checked; malformed input throws Error.
ChainBlob parseChainFixupsBlob(ByteSpan blob);
ChainBlob parseChainFixupsBlob(const std::vector<uint8_t>& blob);

} // namespace machochain
