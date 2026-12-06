#include "machochain/chain_starts.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "machochain/byteio.hpp"

namespace machochain {

namespace {

constexpr uint32_t kFixupsHeaderSize = 28;
constexpr uint32_t kSegmentFixedSize = 22; // size/page_size/format/segment_offset/maxvalid/page_count

void checkOffsetFits(std::size_t value, const char* what) {
    if (value > static_cast<std::size_t>(UINT32_MAX)) {
        throw Error(std::string(what) + " exceeds 32-bit offset range");
    }
}

} // namespace

std::vector<LaidPageChain> layOutSegment(const SegmentChainPlan& plan) {
    if (plan.pageSize < 8) {
        throw Error("chain segment page_size must be at least 8 bytes");
    }

    std::map<uint32_t, std::vector<const ChainSitePlan*>> pages;
    for (const ChainSitePlan& site : plan.sites) {
        if (site.offsetInPage >= plan.pageSize) {
            throw Error("chain site offset lies outside its page");
        }
        if ((site.offsetInPage & 7u) != 0) {
            throw Error("64-bit chain slot offset must be 8-byte aligned");
        }
        if (static_cast<uint64_t>(site.offsetInPage) + 8u > plan.pageSize) {
            throw Error("chain slot extends past the end of its page");
        }
        pages[site.pageIndex].push_back(&site);
    }

    std::vector<LaidPageChain> result;
    result.reserve(pages.size());

    for (auto& [pageIndex, sites] : pages) {
        std::sort(sites.begin(), sites.end(),
                  [](const ChainSitePlan* lhs, const ChainSitePlan* rhs) {
                      return lhs->offsetInPage < rhs->offsetInPage;
                  });
        for (std::size_t i = 1; i < sites.size(); ++i) {
            if (sites[i - 1]->offsetInPage == sites[i]->offsetInPage) {
                throw Error("two chain fixups share the same pointer slot");
            }
        }

        LaidPageChain chain;
        chain.pageIndex = pageIndex;
        chain.sites = std::move(sites);
        chain.nextFields.resize(chain.sites.size(), 0);

        for (std::size_t i = 0; i + 1 < chain.sites.size(); ++i) {
            const uint32_t current = chain.sites[i]->offsetInPage;
            const uint32_t following = chain.sites[i + 1]->offsetInPage;
            const uint32_t delta = following - current;
            if ((delta % CHAIN64_NEXT_STRIDE_BYTES) != 0) {
                throw Error("chain next distance is not a multiple of the 4-byte stride");
            }
            const uint32_t units = delta / CHAIN64_NEXT_STRIDE_BYTES;
            if (units > CHAIN64_NEXT_MAX) {
                throw Error("chain next jump does not fit the 12-bit next field");
            }
            chain.nextFields[i] = static_cast<uint16_t>(units);
        }

        chain.firstStartOffset = static_cast<uint16_t>(chain.sites.front()->offsetInPage);
        if (chain.firstStartOffset >= CHAIN_START_MULTI) {
            throw Error("first chain start offset collides with START_MULTI marker");
        }
        result.push_back(std::move(chain));
    }

    std::sort(result.begin(), result.end(),
              [](const LaidPageChain& lhs, const LaidPageChain& rhs) {
                  return lhs.pageIndex < rhs.pageIndex;
              });
    return result;
}

std::vector<uint16_t> computePageStarts(const SegmentChainPlan& plan) {
    uint32_t maxPage = 0;
    bool hasSite = false;
    for (const ChainSitePlan& site : plan.sites) {
        if (!hasSite || site.pageIndex > maxPage) {
            maxPage = site.pageIndex;
            hasSite = true;
        }
    }

    uint32_t pageCount = plan.pageCount;
    if (pageCount == 0) {
        pageCount = hasSite ? (maxPage + 1u) : 0;
    } else if (hasSite && pageCount <= maxPage) {
        throw Error("segment pageCount does not cover a referenced page index");
    }
    if (pageCount > static_cast<uint32_t>(UINT16_MAX)) {
        throw Error("segment page_count exceeds uint16 range");
    }

    std::vector<uint16_t> pageStarts(static_cast<std::size_t>(pageCount), CHAIN_START_NONE);
    const std::vector<LaidPageChain> chains = layOutSegment(plan);
    for (const LaidPageChain& chain : chains) {
        if (chain.pageIndex >= pageStarts.size()) {
            throw Error("laid chain page index outside page_start array");
        }
        pageStarts[chain.pageIndex] = chain.firstStartOffset;
    }
    return pageStarts;
}

void encodeChainedSites(MemoryImage& image, const ChainFixupsModel& model) {
    for (const SegmentChainPlan& plan : model.segments) {
        SegmentImage& segment = image.segment(plan.imageSegmentIndex);
        const std::vector<LaidPageChain> chains = layOutSegment(plan);

        for (const LaidPageChain& chain : chains) {
            for (std::size_t i = 0; i < chain.sites.size(); ++i) {
                const ChainSitePlan& site = *chain.sites[i];
                const uint64_t slotOffset =
                    static_cast<uint64_t>(site.pageIndex) * static_cast<uint64_t>(plan.pageSize) +
                    static_cast<uint64_t>(site.offsetInPage);
                if (slotOffset + 8u > segment.size()) {
                    throw Error("chain slot lies outside the target segment image");
                }

                const uint16_t next = chain.nextFields[i];
                uint64_t word = 0;
                if (!site.bind) {
                    switch (plan.format) {
                    case ChainPtrFormat::Ptr64:
                        word = chain64EncodeRebaseVmAddr(site.target, next);
                        break;
                    case ChainPtrFormat::Ptr64Offset:
                        word = chain64EncodeRebaseOffset(site.target, next);
                        break;
                    default:
                        throw Error("only DYLD_CHAINED_PTR_64 and "
                                    "DYLD_CHAINED_PTR_64_OFFSET are supported");
                    }
                } else {
                    if (site.ordinal >= model.imports.size()) {
                        throw Error("bind ordinal indexes outside the import table");
                    }
                    word = chain64PackBind(Chain64BindFields{site.ordinal, site.addend, next});
                }
                segment.writeSlot64(static_cast<std::size_t>(slotOffset), word);
            }
        }
    }
}

std::vector<uint8_t> writeChainFixupsBlob(const ChainFixupsModel& model) {
    uint32_t segCount = 0;
    for (const SegmentChainPlan& plan : model.segments) {
        if (plan.imageSegmentIndex > UINT32_MAX - 1u) {
            throw Error("segment index too large");
        }
        segCount = std::max(segCount, plan.imageSegmentIndex + 1u);
    }

    // Symbol string pool first so name offsets are known while encoding imports.
    ByteWriter symbols;
    std::vector<uint32_t> nameOffsets(model.imports.size(), 0);
    for (std::size_t i = 0; i < model.imports.size(); ++i) {
        checkOffsetFits(symbols.size(), "symbol pool");
        nameOffsets[i] = static_cast<uint32_t>(symbols.size());
        symbols.cString(model.imports[i].name);
    }

    ByteWriter imports;
    for (std::size_t i = 0; i < model.imports.size(); ++i) {
        const ImportRecord& record = model.imports[i];
        const uint32_t nameOffset = nameOffsets[i];
        switch (model.importsFormat) {
        case 1: {
            if (nameOffset > 0x7FFFFFu) {
                throw Error("name_offset exceeds 23-bit field");
            }
            uint32_t packed = static_cast<uint32_t>(record.libOrdinal & 0xFFu);
            if (record.weakImport) {
                packed |= (1u << 8);
            }
            packed |= (nameOffset & 0x7FFFFFu) << 9;
            imports.u32le(packed);
            break;
        }
        case 2: {
            if (nameOffset > 0x7FFFFFu) {
                throw Error("name_offset exceeds 23-bit field");
            }
            uint32_t packed = static_cast<uint32_t>(record.libOrdinal & 0xFFu);
            if (record.weakImport) {
                packed |= (1u << 8);
            }
            packed |= (nameOffset & 0x7FFFFFu) << 9;
            imports.u32le(packed);
            const int32_t signedAddend = static_cast<int32_t>(record.addend & 0xFFFFFFFFu);
            imports.u32le(static_cast<uint32_t>(signedAddend));
            break;
        }
        case 3: {
            uint64_t packed = static_cast<uint64_t>(record.libOrdinal & 0xFFFFu);
            if (record.weakImport) {
                packed |= (UINT64_C(1) << 16);
            }
            packed |= static_cast<uint64_t>(nameOffset) << 32;
            imports.u64le(packed);
            imports.u64le(record.addend);
            break;
        }
        default:
            throw Error("unsupported dyld_chained import format");
        }
    }

    ByteWriter starts;
    const std::size_t imageSizePatch = starts.size();
    starts.u32le(0); // dyld_chained_starts_in_image.size (patched)
    starts.u32le(segCount);
    const std::size_t offsetTablePosition = starts.size();
    for (uint32_t i = 0; i < segCount; ++i) {
        starts.u32le(0); // seg_info_offset[i] (patched)
    }

    for (const SegmentChainPlan& plan : model.segments) {
        const std::vector<uint16_t> pageStarts = computePageStarts(plan);
        if (plan.pageSize > static_cast<uint32_t>(UINT16_MAX)) {
            throw Error("segment page_size exceeds uint16 wire field");
        }
        const std::size_t segmentOffset = starts.size();
        if (segmentOffset > UINT32_MAX) {
            throw Error("starts image too large");
        }
        starts.patchU32le(offsetTablePosition +
                              static_cast<std::size_t>(plan.imageSegmentIndex) * 4u,
                          static_cast<uint32_t>(segmentOffset));

        const uint32_t structSize =
            kSegmentFixedSize + static_cast<uint32_t>(2u * pageStarts.size());
        starts.u32le(structSize);
        starts.u16le(static_cast<uint16_t>(plan.pageSize));
        starts.u16le(static_cast<uint16_t>(plan.format));
        starts.u64le(plan.segmentOffset);
        starts.u32le(plan.maxValidPointer);
        starts.u16le(static_cast<uint16_t>(pageStarts.size()));
        for (uint16_t pageStart : pageStarts) {
            starts.u16le(pageStart);
        }
    }
    starts.patchU32le(imageSizePatch, static_cast<uint32_t>(starts.size()));

    checkOffsetFits(starts.size(), "starts image");
    checkOffsetFits(imports.size(), "imports table");
    checkOffsetFits(symbols.size(), "symbol pool");
    const uint32_t startsOffset = kFixupsHeaderSize;
    const uint32_t importsOffset =
        startsOffset + static_cast<uint32_t>(starts.size());
    const uint32_t symbolsOffset =
        importsOffset + static_cast<uint32_t>(imports.size());

    ByteWriter output;
    output.u32le(model.fixupsVersion);
    output.u32le(startsOffset);
    output.u32le(importsOffset);
    output.u32le(symbolsOffset);
    output.u32le(static_cast<uint32_t>(model.imports.size()));
    output.u32le(model.importsFormat);
    output.u32le(model.symbolsFormat);
    output.writeBytes(starts.buffer());
    output.writeBytes(imports.buffer());
    output.writeBytes(symbols.buffer());
    return output.take();
}

ChainBlob parseChainFixupsBlob(ByteSpan blob) {
    if (blob.size() < kFixupsHeaderSize) {
        throw Error("chained fixups payload shorter than dyld_chained_fixups_header");
    }

    ByteReader header(blob);
    ChainBlob result;
    result.fixupsVersion = header.u32le();
    result.startsOffset = header.u32le();
    result.importsOffset = header.u32le();
    result.symbolsOffset = header.u32le();
    result.importsCount = header.u32le();
    result.importsFormat = header.u32le();
    result.symbolsFormat = header.u32le();

    if (result.importsFormat != 1 && result.importsFormat != 2 && result.importsFormat != 3) {
        throw Error("unknown dyld_chained_fixups imports_format");
    }

    // ---- dyld_chained_starts_in_image ----
    if (static_cast<uint64_t>(result.startsOffset) + 8u > blob.size()) {
        throw Error("starts_offset points outside the fixups blob");
    }
    ByteReader imageReader(blob.data() + result.startsOffset, blob.size() - result.startsOffset);
    const uint32_t imageSize = imageReader.u32le();
    const uint32_t segCount = imageReader.u32le();
    if (imageSize < 8u) {
        throw Error("dyld_chained_starts_in_image size too small");
    }
    if (static_cast<uint64_t>(result.startsOffset) + imageSize > blob.size()) {
        throw Error("dyld_chained_starts_in_image size exceeds payload");
    }
    if (static_cast<uint64_t>(8u) + static_cast<uint64_t>(4u) * segCount > imageSize) {
        throw Error("seg_info_offset table exceeds starts image size");
    }

    std::vector<uint32_t> segInfoOffsets(segCount, 0);
    for (uint32_t i = 0; i < segCount; ++i) {
        segInfoOffsets[i] = imageReader.u32le();
    }

    result.segments.resize(segCount);
    for (uint32_t i = 0; i < segCount; ++i) {
        const uint32_t segInfoOffset = segInfoOffsets[i];
        if (segInfoOffset == 0) {
            continue;
        }
        if (static_cast<uint64_t>(segInfoOffset) + kSegmentFixedSize > imageSize) {
            throw Error("segment info offset/head outside starts image");
        }

        const std::size_t segmentAbsolute =
            static_cast<std::size_t>(result.startsOffset) + segInfoOffset;
        ByteReader segmentReader(blob.data() + segmentAbsolute,
                                 static_cast<std::size_t>(imageSize - segInfoOffset));

        ParsedChainSegment segment;
        segment.structSize = segmentReader.u32le();
        segment.pageSize = segmentReader.u16le();
        segment.format = static_cast<ChainPtrFormat>(segmentReader.u16le());
        segment.segmentOffset = segmentReader.u64le();
        segment.maxValidPointer = segmentReader.u32le();
        segment.pageCount = segmentReader.u16le();

        const uint64_t minimumStructSize =
            kSegmentFixedSize + static_cast<uint64_t>(2u) * segment.pageCount;
        if (segment.structSize < minimumStructSize) {
            throw Error("dyld_chained_starts_in_segment size smaller than page_start array");
        }
        if (static_cast<uint64_t>(segInfoOffset) + segment.structSize > imageSize) {
            throw Error("dyld_chained_starts_in_segment extends past starts image");
        }
        if (segment.pageSize == 0) {
            throw Error("segment page_size must not be zero");
        }

        segment.pageStarts.resize(segment.pageCount);
        for (uint16_t& pageStart : segment.pageStarts) {
            pageStart = segmentReader.u16le();
        }

        const uint64_t trailingBytes =
            static_cast<uint64_t>(segment.structSize) - minimumStructSize;
        if ((trailingBytes & 1u) != 0) {
            throw Error("trailing chain_starts list has odd byte length");
        }
        segment.chainStarts.resize(static_cast<std::size_t>(trailingBytes / 2u));
        for (uint16_t& chainStart : segment.chainStarts) {
            chainStart = segmentReader.u16le();
        }

        segment.present = true;
        result.segments[i] = std::move(segment);
    }

    // ---- imports table ----
    const uint32_t recordSize = result.importsFormat == 1 ? 4u
                                : result.importsFormat == 2 ? 8u
                                                            : 16u;
    const uint64_t importsEnd =
        static_cast<uint64_t>(result.importsOffset) +
        static_cast<uint64_t>(result.importsCount) * recordSize;
    if (result.importsOffset > blob.size() || importsEnd > blob.size()) {
        throw Error("imports table range outside fixups payload");
    }
    if (result.symbolsOffset > blob.size()) {
        throw Error("symbols_offset outside fixups payload");
    }

    ByteReader importsReader(blob.data() + result.importsOffset,
                             static_cast<std::size_t>(
                                 blob.size() - result.importsOffset));
    result.imports.resize(result.importsCount);
    for (uint32_t i = 0; i < result.importsCount; ++i) {
        ImportRecord record;
        uint32_t nameOffset = 0;

        if (result.importsFormat == 1) {
            const uint32_t packed = importsReader.u32le();
            record.libOrdinal = static_cast<uint16_t>(packed & 0xFFu);
            record.weakImport = ((packed >> 8) & 1u) != 0;
            nameOffset = (packed >> 9) & 0x7FFFFFu;
        } else if (result.importsFormat == 2) {
            const uint32_t packed = importsReader.u32le();
            record.libOrdinal = static_cast<uint16_t>(packed & 0xFFu);
            record.weakImport = ((packed >> 8) & 1u) != 0;
            nameOffset = (packed >> 9) & 0x7FFFFFu;
            const uint32_t addendBits = importsReader.u32le();
            record.addend = static_cast<uint64_t>(static_cast<int64_t>(
                static_cast<int32_t>(addendBits)));
        } else {
            const uint64_t packed = importsReader.u64le();
            record.libOrdinal = static_cast<uint16_t>(packed & 0xFFFFu);
            record.weakImport = ((packed >> 16) & 1u) != 0;
            nameOffset = static_cast<uint32_t>(packed >> 32);
            record.addend = importsReader.u64le();
        }

        const uint64_t nameAbsolute =
            static_cast<uint64_t>(result.symbolsOffset) + nameOffset;
        if (nameAbsolute >= blob.size()) {
            throw Error("import symbol name offset outside fixups payload");
        }
        ByteReader nameReader(blob.data() + static_cast<std::size_t>(nameAbsolute),
                              blob.size() - static_cast<std::size_t>(nameAbsolute));
        record.name = std::string(nameReader.cString());
        result.imports[static_cast<std::size_t>(i)] = std::move(record);
    }

    return result;
}

ChainBlob parseChainFixupsBlob(const std::vector<uint8_t>& blob) {
    return parseChainFixupsBlob(ByteSpan(blob.data(), blob.size()));
}

} // namespace machochain
