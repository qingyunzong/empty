#include <cstdint>
#include <string>
#include <vector>

#include "mc_test.hpp"
#include "machochain/byteio.hpp"
#include "machochain/chain_format.hpp"
#include "machochain/chain_starts.hpp"

using namespace machochain;

MC_TEST("chain.bitpack.rebase_exact_field_positions") {
    Chain64RebaseFields fields;
    fields.target = 0x123456789ULL;
    fields.high8 = 0xAB;
    fields.next = 0xABC;

    const uint64_t word = chain64PackRebase(fields);

    CHECK_EQ(word & CHAIN64_REBASE_TARGET_MASK, 0x123456789ULL);
    CHECK_EQ((word & CHAIN64_HIGH8_MASK) >> CHAIN64_HIGH8_SHIFT, 0xABULL);
    CHECK_EQ((word & CHAIN64_NEXT_MASK) >> CHAIN64_NEXT_SHIFT, 0xABCULL);
    CHECK_EQ(word >> CHAIN64_BIND_SHIFT, 0ULL);
    CHECK_EQ((word & CHAIN64_REBASE_RESERVED_MASK), 0ULL);

    const Chain64RebaseFields decoded = chain64DecodeRebase(word);
    CHECK_EQ(decoded.target, fields.target);
    CHECK_EQ(static_cast<unsigned>(decoded.high8), 0xABu);
    CHECK_EQ(static_cast<unsigned>(decoded.next), 0xABCu);

    CHECK_EQ(chain64RebaseVmAddr(decoded),
             0xAB00000000000000ULL | 0x123456789ULL);
    CHECK_EQ(chain64RebaseOffset44(decoded), 0xAB123456789ULL);
}

MC_TEST("chain.bitpack.bind_exact_field_positions") {
    Chain64BindFields fields;
    fields.ordinal = 0xABCDEFu;
    fields.addend = 0x7F;
    fields.next = 0xFFF;

    const uint64_t word = chain64PackBind(fields);

    CHECK_EQ(word & CHAIN64_ORDINAL_MASK, 0xABCDEFULL);
    CHECK_EQ((word & CHAIN64_BIND_ADDEND_MASK) >> CHAIN64_BIND_ADDEND_SHIFT, 0x7FULL);
    CHECK_EQ((word & CHAIN64_NEXT_MASK) >> CHAIN64_NEXT_SHIFT, 0xFFFULL);
    CHECK_EQ(word & CHAIN64_BIND_BIT, CHAIN64_BIND_BIT);
    CHECK_EQ((word & CHAIN64_BIND_RESERVED_MASK), 0ULL);

    const Chain64BindFields decoded = chain64DecodeBind(word);
    CHECK_EQ(decoded.ordinal, 0xABCDEFu);
    CHECK_EQ(static_cast<unsigned>(decoded.addend), 0x7Fu);
    CHECK_EQ(static_cast<unsigned>(decoded.next), 0xFFFu);
}

MC_TEST("chain.bitpack.range_validation") {
    Chain64RebaseFields badTarget;
    badTarget.target = (1ULL << 36);
    CHECK_THROWS_ERROR(chain64PackRebase(badTarget));

    Chain64RebaseFields badNext;
    badNext.target = 0x1000;
    badNext.next = 4096;
    CHECK_THROWS_ERROR(chain64PackRebase(badNext));

    Chain64BindFields badOrdinal;
    badOrdinal.ordinal = (1u << 24);
    CHECK_THROWS_ERROR(chain64PackBind(badOrdinal));

    Chain64BindFields badBindNext;
    badBindNext.ordinal = 1;
    badBindNext.next = 0x1000;
    CHECK_THROWS_ERROR(chain64PackBind(badBindNext));

    CHECK_THROWS_ERROR(chain64EncodeRebaseVmAddr(1ULL << 40, 0));
    CHECK_THROWS_ERROR(chain64EncodeRebaseOffset(1ULL << 44, 0));
}

MC_TEST("chain.encode.vm_address_high8_scramble_roundtrip") {
    const uint64_t lowAddress = 0x100001234ULL;
    const uint64_t lowWord = chain64EncodeRebaseVmAddr(lowAddress, 2);
    const Chain64RebaseFields lowDecoded = chain64DecodeRebase(lowWord);
    CHECK_EQ(lowDecoded.high8, 0u);
    CHECK_EQ(chain64RebaseVmAddr(lowDecoded), lowAddress);
    CHECK_EQ(lowDecoded.next, 2u);

    const uint64_t highAddress = 0x8000000000001000ULL;
    const uint64_t highWord = chain64EncodeRebaseVmAddr(highAddress, 0);
    const Chain64RebaseFields highDecoded = chain64DecodeRebase(highWord);
    CHECK_EQ(static_cast<unsigned>(highDecoded.high8), 0x80u);
    CHECK_EQ(chain64RebaseVmAddr(highDecoded), highAddress);
}

MC_TEST("chain.uleb128.strict_codec_and_overflow") {
    const uint64_t values[] = {0, 1, 127, 128, 16383, 16384, 0x10000000ULL,
                               UINT64_MAX};
    for (uint64_t value : values) {
        ByteWriter writer;
        writer.uleb128(value);
        ByteReader reader(writer.span());
        CHECK_EQ(reader.uleb128(), value);
        CHECK(reader.atEnd());
    }

    const std::vector<uint8_t> overflow = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                           0xFF, 0xFF, 0xFF, 0xFF, 0x02};
    ByteReader overflowReader(overflow.data(), overflow.size());
    CHECK_THROWS_ERROR(overflowReader.uleb128());

    const std::vector<uint8_t> truncated = {0x80};
    ByteReader truncatedReader(truncated.data(), truncated.size());
    CHECK_THROWS_ERROR(truncatedReader.uleb128());

    const std::vector<uint8_t> tooLong(11, 0x80);
    ByteReader tooLongReader(tooLong.data(), tooLong.size());
    CHECK_THROWS_ERROR(tooLongReader.uleb128());
}

namespace {

ChainFixupsModel makeRoundtripModel(uint32_t importFormat) {
    ChainFixupsModel model;
    model.importsFormat = importFormat;
    model.imports.push_back(ImportRecord{"printf", 1, false, 0});
    model.imports.push_back(ImportRecord{"weak_sym", 2, true, 0x100});
    if (importFormat == 2) {
        model.imports[1].addend = static_cast<uint64_t>(-static_cast<int64_t>(0x10));
    }

    SegmentChainPlan segment;
    segment.imageSegmentIndex = 0;
    segment.format = ChainPtrFormat::Ptr64;
    segment.pageSize = 0x1000;
    segment.segmentOffset = 0x100000000ULL;
    segment.pageCount = 3; // page 1 stays empty

    ChainSitePlan r0;
    r0.pageIndex = 0;
    r0.offsetInPage = 0x000;
    r0.target = 0x100001000ULL;
    segment.sites.push_back(r0);

    ChainSitePlan b0;
    b0.pageIndex = 0;
    b0.offsetInPage = 0x080;
    b0.bind = true;
    b0.ordinal = 0;
    b0.addend = 4;
    segment.sites.push_back(b0);

    ChainSitePlan r2;
    r2.pageIndex = 2;
    r2.offsetInPage = 0x100;
    r2.target = 0x100003000ULL;
    segment.sites.push_back(r2);

    ChainSitePlan b2;
    b2.pageIndex = 2;
    b2.offsetInPage = 0x200;
    b2.bind = true;
    b2.ordinal = 1;
    segment.sites.push_back(b2);

    model.segments.push_back(std::move(segment));
    return model;
}

} // namespace

MC_TEST("chain.blob.roundtrip_format1_with_empty_page") {
    ChainFixupsModel model = makeRoundtripModel(1);
    const std::vector<uint8_t> bytes = writeChainFixupsBlob(model);
    CHECK(bytes.size() >= 28);
    CHECK_EQ(static_cast<uint32_t>(bytes[0]), 0u); // fixups_version low byte

    const ChainBlob blob = parseChainFixupsBlob(bytes);
    CHECK_EQ(blob.importsFormat, 1u);
    CHECK_EQ(blob.imports.size(), 2u);
    CHECK_EQ(blob.imports[0].name, std::string("printf"));
    CHECK_EQ(static_cast<unsigned>(blob.imports[0].libOrdinal), 1u);
    CHECK(!blob.imports[0].weakImport);
    CHECK_EQ(blob.imports[1].name, std::string("weak_sym"));
    CHECK(blob.imports[1].weakImport);

    CHECK_EQ(blob.segments.size(), 1u);
    const ParsedChainSegment& segment = blob.segments[0];
    CHECK(segment.present);
    CHECK_EQ(static_cast<unsigned>(segment.format),
             static_cast<unsigned>(ChainPtrFormat::Ptr64));
    CHECK_EQ(segment.pageSize, 0x1000u);
    CHECK_EQ(segment.segmentOffset, 0x100000000ULL);
    CHECK_EQ(segment.pageStarts.size(), 3u);
    CHECK_EQ(static_cast<unsigned>(segment.pageStarts[0]), 0x0000u);
    CHECK_EQ(static_cast<unsigned>(segment.pageStarts[1]), CHAIN_START_NONE);
    CHECK_EQ(static_cast<unsigned>(segment.pageStarts[2]), 0x0100u);
}

MC_TEST("chain.blob.roundtrip_import_addend_formats") {
    for (uint32_t format : {2u, 3u}) {
        ChainFixupsModel model = makeRoundtripModel(format);
        if (format == 3) {
            model.imports[1].addend = 0x0123456789ABCDEFULL;
        }
        const std::vector<uint8_t> bytes = writeChainFixupsBlob(model);
        const ChainBlob blob = parseChainFixupsBlob(bytes);
        CHECK_EQ(blob.importsFormat, format);
        CHECK_EQ(blob.imports[1].name, std::string("weak_sym"));
        if (format == 2) {
            CHECK_EQ(blob.imports[1].addend,
                     static_cast<uint64_t>(static_cast<int64_t>(-0x10)));
        } else {
            CHECK_EQ(blob.imports[1].addend, 0x0123456789ABCDEFULL);
        }
    }
}

MC_TEST("chain.blob.rejects_truncated_and_out_of_bounds") {
    const ChainFixupsModel model = makeRoundtripModel(1);
    const std::vector<uint8_t> valid = writeChainFixupsBlob(model);

    CHECK_THROWS_ERROR(parseChainFixupsBlob(ByteSpan{}));
    std::vector<uint8_t> shortBlob(12, 0);
    CHECK_THROWS_ERROR(parseChainFixupsBlob(shortBlob));

    std::vector<uint8_t> truncated(valid.begin(), valid.begin() + 32);
    CHECK_THROWS_ERROR(parseChainFixupsBlob(truncated));

    // Corrupt starts_offset to point past the payload.
    std::vector<uint8_t> badStarts = valid;
    badStarts[4] = 0xFF;
    badStarts[5] = 0xFF;
    badStarts[6] = 0xFF;
    badStarts[7] = 0xFF;
    CHECK_THROWS_ERROR(parseChainFixupsBlob(badStarts));

    // Hand-crafted starts image with a seg_info_offset beyond the image.
    ByteWriter malicious;
    malicious.u32le(0);    // fixups_version
    malicious.u32le(28);   // starts_offset
    malicious.u32le(1000); // imports_offset (unused by this failure)
    malicious.u32le(1000); // symbols_offset
    malicious.u32le(0);    // imports_count
    malicious.u32le(1);    // imports_format
    malicious.u32le(0);    // symbols_format
    malicious.u32le(12);   // starts image size = 8 + 4*1
    malicious.u32le(1);    // seg_count
    malicious.u32le(999);  // seg_info_offset out of image
    CHECK_THROWS_ERROR(parseChainFixupsBlob(malicious.span()));

    // Imports table range beyond payload.
    ByteWriter badImports;
    badImports.u32le(0);
    badImports.u32le(28);
    badImports.u32le(28);   // imports right after header
    badImports.u32le(28);
    badImports.u32le(100);  // imports_count with only header bytes
    badImports.u32le(1);
    badImports.u32le(0);
    CHECK_THROWS_ERROR(parseChainFixupsBlob(badImports.span()));
}

MC_TEST("chain.layout.rejects_misaligned_duplicate_and_oversized_link") {
    SegmentChainPlan misaligned;
    misaligned.pageSize = 0x1000;
    ChainSitePlan site;
    site.offsetInPage = 0x004; // not 8-aligned
    misaligned.sites.push_back(site);
    CHECK_THROWS_ERROR(layOutSegment(misaligned));

    SegmentChainPlan duplicate;
    duplicate.pageSize = 0x1000;
    ChainSitePlan a;
    a.offsetInPage = 0x100;
    ChainSitePlan b;
    b.offsetInPage = 0x100;
    duplicate.sites.push_back(a);
    duplicate.sites.push_back(b);
    CHECK_THROWS_ERROR(layOutSegment(duplicate));

    SegmentChainPlan hugeJump;
    hugeJump.pageSize = 0x10000;
    ChainSitePlan first;
    first.offsetInPage = 0x0000;
    ChainSitePlan last;
    last.offsetInPage = 0xFFF8;
    hugeJump.sites.push_back(first);
    hugeJump.sites.push_back(last);
    CHECK_THROWS_ERROR(layOutSegment(hugeJump));

    SegmentChainPlan emptyPages;
    emptyPages.pageSize = 0x1000;
    emptyPages.pageCount = 5;
    ChainSitePlan only;
    only.pageIndex = 4;
    only.offsetInPage = 0x20;
    emptyPages.sites.push_back(only);
    const std::vector<uint16_t> starts = computePageStarts(emptyPages);
    CHECK_EQ(starts.size(), 5u);
    CHECK_EQ(static_cast<unsigned>(starts[0]), CHAIN_START_NONE);
    CHECK_EQ(static_cast<unsigned>(starts[3]), CHAIN_START_NONE);
    CHECK_EQ(static_cast<unsigned>(starts[4]), 0x20u);
}
