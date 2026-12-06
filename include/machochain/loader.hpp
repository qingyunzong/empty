#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "machochain/chain_starts.hpp"
#include "machochain/image.hpp"

namespace machochain {

struct LoadOptions {
    // Added to PTR_64 link-time VM addresses (runtime base - link base).
    uint64_t slide = 0;
    // Link-time image base used for DYLD_CHAINED_PTR_64_OFFSET targets:
    // patched = imageLinkBase + slide + encodedOffset.
    uint64_t imageLinkBase = 0;
    // Read back every patched slot and compare with the computed value.
    bool verifyAfterPatch = true;
};

// Resolves an import record to the runtime address of the external symbol.
// `pointerAddend` is the 8-bit addend embedded in the bind word.
using ResolveImportFn =
    std::function<uint64_t(const ImportRecord& import, uint32_t ordinal,
                            uint8_t pointerAddend)>;

struct AppliedFixup {
    uint32_t segmentIndex = 0;
    uint32_t pageIndex = 0;
    uint32_t offsetInPage = 0;
    uint32_t slotOffsetInSegment = 0;
    bool isBind = false;

    uint32_t ordinal = 0;       // bind
    uint8_t pointerAddend = 0;  // bind
    uint64_t encodedTarget = 0; // decoded rebase target/offset before slide

    uint64_t rawWord = 0;
    uint64_t patchedValue = 0;
};

struct LoadReport {
    uint64_t slide = 0;
    std::size_t rebaseCount = 0;
    std::size_t bindCount = 0;
    std::vector<AppliedFixup> fixups;
};

// Walks every segment/page chain in the parsed blob, validates all links and
// bounds, then applies every rebase/bind pointer in place and verifies the
// write by read-back. Malformed chains throw Error without partial guarantees
// being relied upon by callers (validation precedes mutation).
LoadReport loadChainedFixups(MemoryImage& image, const ChainBlob& blob,
                             uint64_t slide, const ResolveImportFn& resolver,
                             LoadOptions options = {});

// Validation-only chain walk. Returns the total number of chain sites found.
// Throws Error for out-of-page next links, misaligned slots, cycles,
// out-of-range ordinals or blob/image index mismatches.
std::size_t validateChainedLayout(const MemoryImage& image, const ChainBlob& blob);

} // namespace machochain
