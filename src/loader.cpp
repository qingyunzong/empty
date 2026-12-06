#include "machochain/loader.hpp"

#include <cstdint>
#include <unordered_set>
#include <vector>

#include "machochain/chain_format.hpp"
#include "machochain/error.hpp"

namespace machochain {

namespace {

// Collects the initial page-relative offsets of every independent chain that
// starts on one page. Handles a plain single start, START_NONE (empty page)
// and the START_MULTI trailing chain_starts overflow list.
std::vector<uint32_t> collectPageStarts(const ParsedChainSegment& segment,
                                       uint16_t rawStart) {
    std::vector<uint32_t> starts;
    if (rawStart == CHAIN_START_NONE) {
        return starts;
    }

    if ((rawStart & CHAIN_START_MULTI) == 0) {
        const uint32_t offset = static_cast<uint32_t>(rawStart);
        if (offset >= segment.pageSize) {
            throw Error("page start offset lies outside its page");
        }
        starts.push_back(offset);
        return starts;
    }

    uint32_t index = static_cast<uint32_t>(rawStart & CHAIN_START_INDEX_MASK);
    if (index >= segment.chainStarts.size()) {
        throw Error("START_MULTI index points outside chain_starts list");
    }
    while (true) {
        const uint16_t entry = segment.chainStarts[static_cast<std::size_t>(index)];
        const uint32_t offset = static_cast<uint32_t>(entry & CHAIN_START_INDEX_MASK);
        if (offset >= segment.pageSize) {
            throw Error("chain_starts entry lies outside its page");
        }
        starts.push_back(offset);
        if ((entry & CHAIN_START_LAST) != 0) {
            break;
        }
        ++index;
        if (index >= segment.chainStarts.size()) {
            throw Error("unterminated START_MULTI chain_starts list");
        }
    }
    return starts;
}

std::vector<AppliedFixup> walkChains(const MemoryImage& image, const ChainBlob& blob,
                                     const ResolveImportFn* resolver,
                                     uint64_t slide, uint64_t imageLinkBase) {
    if (blob.segments.size() > image.segments().size()) {
        throw Error("chained starts reference more segments than the memory image");
    }
    if (resolver != nullptr && !*resolver) {
        throw Error("import symbol resolver callback is empty");
    }

    std::vector<AppliedFixup> fixups;

    for (uint32_t segmentIndex = 0; segmentIndex < blob.segments.size();
         ++segmentIndex) {
        const ParsedChainSegment& segment = blob.segments[segmentIndex];
        if (!segment.present) {
            continue;
        }
        if (segment.format != ChainPtrFormat::Ptr64 &&
            segment.format != ChainPtrFormat::Ptr64Offset) {
            throw Error("loader only executes DYLD_CHAINED_PTR_64 / "
                        "DYLD_CHAINED_PTR_64_OFFSET chains");
        }

        const SegmentImage& imageSegment = image.segment(segmentIndex);
        const uint32_t pageSize = segment.pageSize;
        if (pageSize < 8) {
            throw Error("segment page_size is invalid");
        }

            for (uint32_t pageIndex = 0; pageIndex < segment.pageStarts.size();
                 ++pageIndex) {
            const std::vector<uint32_t> starts =
                collectPageStarts(segment, segment.pageStarts[pageIndex]);

            for (uint32_t initialOffset : starts) {
                uint32_t offsetInPage = initialOffset;
                std::unordered_set<uint32_t> visitedOffsets;

                while (true) {
                    if (!visitedOffsets.insert(offsetInPage).second) {
                        throw Error("chain links revisit a slot (cyclic chain)");
                    }
                    if ((offsetInPage & 7u) != 0) {
                        throw Error("chain slot is not 8-byte aligned");
                    }
                    if (static_cast<uint64_t>(offsetInPage) + 8u > pageSize) {
                        throw Error("chain slot crosses the page boundary");
                    }

                    const uint64_t slotOffset =
                        static_cast<uint64_t>(pageIndex) * static_cast<uint64_t>(pageSize) +
                        static_cast<uint64_t>(offsetInPage);
                    if (slotOffset + 8u > imageSegment.size()) {
                        throw Error("chain slot lies outside the segment image");
                    }

                    const uint64_t rawWord =
                        imageSegment.readSlot64(static_cast<std::size_t>(slotOffset));

                    AppliedFixup fixup;
                    fixup.segmentIndex = segmentIndex;
                    fixup.pageIndex = pageIndex;
                    fixup.offsetInPage = offsetInPage;
                    fixup.slotOffsetInSegment = static_cast<uint32_t>(slotOffset);
                    fixup.rawWord = rawWord;

                    uint16_t nextField = 0;
                    if (chain64IsBind(rawWord)) {
                        const Chain64BindFields bind = chain64DecodeBind(rawWord);
                        nextField = bind.next;
                        fixup.isBind = true;
                        fixup.ordinal = bind.ordinal;
                        fixup.pointerAddend = bind.addend;
                        if (bind.ordinal >= blob.imports.size()) {
                            throw Error("bind ordinal is outside the import table");
                        }
                        if (resolver != nullptr) {
                            const ImportRecord& import = blob.imports[bind.ordinal];
                            const uint64_t symbolAddress =
                                (*resolver)(import, bind.ordinal, bind.addend);
                            fixup.patchedValue =
                                symbolAddress + import.addend +
                                static_cast<uint64_t>(bind.addend);
                        }
                    } else {
                        const Chain64RebaseFields rebase = chain64DecodeRebase(rawWord);
                        nextField = rebase.next;
                        fixup.isBind = false;
                        if (segment.format == ChainPtrFormat::Ptr64) {
                            fixup.encodedTarget = chain64RebaseVmAddr(rebase);
                            fixup.patchedValue = fixup.encodedTarget + slide;
                        } else {
                            fixup.encodedTarget = chain64RebaseOffset44(rebase);
                            fixup.patchedValue =
                                imageLinkBase + slide + fixup.encodedTarget;
                        }
                    }

                    fixups.push_back(fixup);

                    if (nextField == 0) {
                        break;
                    }
                    const uint64_t delta = chain64NextByteDelta(nextField);
                    const uint64_t nextOffset =
                        static_cast<uint64_t>(offsetInPage) + delta;
                    if (nextOffset >= static_cast<uint64_t>(pageSize) ||
                        nextOffset + 8u > static_cast<uint64_t>(pageSize)) {
                        throw Error("chain `next` link jumps outside its page");
                    }
                    if (nextOffset > static_cast<uint64_t>(UINT32_MAX)) {
                        throw Error("chain offset overflow");
                    }
                    offsetInPage = static_cast<uint32_t>(nextOffset);
                }
            }
        }
    }

    return fixups;
}

} // namespace

std::size_t validateChainedLayout(const MemoryImage& image, const ChainBlob& blob) {
    return walkChains(image, blob, nullptr, 0, 0).size();
}

LoadReport loadChainedFixups(MemoryImage& image, const ChainBlob& blob,
                             uint64_t slide, const ResolveImportFn& resolver,
                             LoadOptions options) {
    if (!resolver) {
        throw Error("loadChainedFixups requires an import resolver callback");
    }

    // Phase 1: validate the complete graph and compute every patched value
    // before mutating the image.
    std::vector<AppliedFixup> fixups =
        walkChains(image, blob, &resolver, slide, options.imageLinkBase);

    LoadReport report;
    report.slide = slide;
    report.fixups = fixups;

    // Phase 2: apply in place and read back for consistency.
    for (const AppliedFixup& fixup : fixups) {
        SegmentImage& segment = image.segment(fixup.segmentIndex);
        segment.writeSlot64(fixup.slotOffsetInSegment, fixup.patchedValue);
        if (options.verifyAfterPatch) {
            const uint64_t readBack =
                segment.readSlot64(fixup.slotOffsetInSegment);
            if (readBack != fixup.patchedValue) {
                throw Error("post-patch consistency verification failed");
            }
        }
        if (fixup.isBind) {
            ++report.bindCount;
        } else {
            ++report.rebaseCount;
        }
    }

    return report;
}

} // namespace machochain
