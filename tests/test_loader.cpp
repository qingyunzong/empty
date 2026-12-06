#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "mc_test.hpp"
#include "machochain/chain_format.hpp"
#include "machochain/chain_starts.hpp"
#include "machochain/error.hpp"
#include "machochain/loader.hpp"

using namespace machochain;

namespace {

constexpr uint64_t kSlide = 0x01234000ULL;

struct MixedFixture {
    MemoryImage image;
    ChainFixupsModel model;
    ChainBlob blob;
    std::map<std::string, uint64_t> symbols;
};

ResolveImportFn makeMapResolver(const MixedFixture& fixture) {
    return [&fixture](const ImportRecord& import, uint32_t /*ordinal*/,
                      uint8_t /*pointerAddend*/) -> uint64_t {
        auto it = fixture.symbols.find(import.name);
        if (it == fixture.symbols.end()) {
            throw Error("test resolver: unknown import symbol " + import.name);
        }
        return it->second;
    };
}

MixedFixture makeMixedFixture() {
    MixedFixture fixture;

    std::vector<uint8_t> textBytes(0x2000, 0);
    fixture.image.addSegment("__TEXT", 0x100000000ULL, std::move(textBytes));

    std::vector<uint8_t> dataBytes(4u * 0x1000u, 0);
    fixture.image.addSegment("__DATA", 0x100004000ULL, std::move(dataBytes));

    fixture.model.importsFormat = 1;
    fixture.model.imports.push_back(ImportRecord{"printf", 1, false, 0});
    fixture.model.imports.push_back(ImportRecord{"malloc", 1, false, 0});
    fixture.model.imports.push_back(ImportRecord{"free", 1, true, 0});

    SegmentChainPlan plan;
    plan.imageSegmentIndex = 1;
    plan.format = ChainPtrFormat::Ptr64;
    plan.pageSize = 0x1000;
    plan.segmentOffset = 0x100004000ULL;
    plan.pageCount = 4; // page 1 is intentionally empty (START_NONE)

    // Inserted in shuffled order per page; the encoder sorts by slot offset.
    ChainSitePlan printfSite;
    printfSite.pageIndex = 0;
    printfSite.offsetInPage = 0x080;
    printfSite.bind = true;
    printfSite.ordinal = 0;

    ChainSitePlan rebaseText;
    rebaseText.pageIndex = 0;
    rebaseText.offsetInPage = 0x000;
    rebaseText.target = 0x100001234ULL;

    ChainSitePlan rebaseData;
    rebaseData.pageIndex = 0;
    rebaseData.offsetInPage = 0x040;
    rebaseData.target = 0x100006100ULL; // __DATA + 0x2100 (page 2)

    plan.sites.push_back(printfSite);
    plan.sites.push_back(rebaseText);
    plan.sites.push_back(rebaseData);

    ChainSitePlan freeSite;
    freeSite.pageIndex = 2;
    freeSite.offsetInPage = 0x3F8;
    freeSite.bind = true;
    freeSite.ordinal = 2;

    ChainSitePlan mallocSite;
    mallocSite.pageIndex = 2;
    mallocSite.offsetInPage = 0x000;
    mallocSite.bind = true;
    mallocSite.ordinal = 1;
    mallocSite.addend = 4;

    ChainSitePlan rebasePage2;
    rebasePage2.pageIndex = 2;
    rebasePage2.offsetInPage = 0x200;
    rebasePage2.target = 0x100007000ULL; // __DATA + 0x3000 (page 3 start)

    plan.sites.push_back(freeSite);
    plan.sites.push_back(mallocSite);
    plan.sites.push_back(rebasePage2);

    ChainSitePlan rebasePage3;
    rebasePage3.pageIndex = 3;
    rebasePage3.offsetInPage = 0x100;
    rebasePage3.target = 0x100001800ULL; // __TEXT + 0x1800
    plan.sites.push_back(rebasePage3);

    fixture.model.segments.push_back(std::move(plan));

    encodeChainedSites(fixture.image, fixture.model);
    const std::vector<uint8_t> blobBytes = writeChainFixupsBlob(fixture.model);
    fixture.blob = parseChainFixupsBlob(blobBytes);

    fixture.symbols["printf"] = 0x1000000000ULL;
    fixture.symbols["malloc"] = 0x100010000ULL;
    fixture.symbols["free"] = 0x100020000ULL;
    return fixture;
}

struct ExpectedSlot {
    uint32_t segmentOffset;
    uint64_t expected;
};

const std::vector<ExpectedSlot>& expectedMixedSlots() {
    static const std::vector<ExpectedSlot> slots = {
        {0x0000, 0x101235234ULL}, // R1: 0x100001234 + slide
        {0x0040, 0x10123A100ULL}, // R2: 0x100006100 + slide
        {0x0080, 0x1000000000ULL}, // printf
        {0x2000, 0x100010004ULL}, // malloc + addend 4
        {0x2200, 0x10123B000ULL}, // R3: 0x100007000 + slide
        {0x23F8, 0x100020000ULL}, // free
        {0x3100, 0x101235800ULL}, // R4: 0x100001800 + slide
    };
    return slots;
}

struct OffsetFixture {
    MemoryImage image;
    ChainBlob blob;
    std::map<std::string, uint64_t> symbols;
};

OffsetFixture makeOffsetFixture() {
    OffsetFixture fixture;
    std::vector<uint8_t> dataBytes(2u * 0x1000u, 0);
    fixture.image.addSegment("__DATA", 0, std::move(dataBytes));

    ChainFixupsModel model;
    model.importsFormat = 1;
    model.imports.push_back(ImportRecord{"ext_symbol", 1, false, 0});

    SegmentChainPlan plan;
    plan.imageSegmentIndex = 0;
    plan.format = ChainPtrFormat::Ptr64Offset;
    plan.pageSize = 0x1000;
    plan.pageCount = 2; // page 1 empty

    ChainSitePlan rebase;
    rebase.pageIndex = 0;
    rebase.offsetInPage = 0x000;
    rebase.target = 0x0A00; // 44-bit image-relative offset

    ChainSitePlan bind;
    bind.pageIndex = 0;
    bind.offsetInPage = 0x100;
    bind.bind = true;
    bind.ordinal = 0;
    bind.addend = 2;

    plan.sites.push_back(rebase);
    plan.sites.push_back(bind);
    model.segments.push_back(std::move(plan));

    encodeChainedSites(fixture.image, model);
    fixture.blob = parseChainFixupsBlob(writeChainFixupsBlob(model));
    fixture.symbols["ext_symbol"] = 0x20000ULL;
    return fixture;
}

} // namespace

MC_TEST("loader.multi_page_mixed_rebase_bind_with_empty_page") {
    MixedFixture fixture = makeMixedFixture();
    SegmentImage& dataSegment = fixture.image.segment(1);

    // Metadata round-trip: page starts incl. the NONE empty page.
    CHECK_EQ(fixture.blob.segments.size(), 2u);
    CHECK(!fixture.blob.segments[0].present);
    const ParsedChainSegment& chainSegment = fixture.blob.segments[1];
    CHECK(chainSegment.present);
    CHECK_EQ(chainSegment.pageStarts.size(), 4u);
    CHECK_EQ(static_cast<unsigned>(chainSegment.pageStarts[0]), 0x0000u);
    CHECK_EQ(static_cast<unsigned>(chainSegment.pageStarts[1]), CHAIN_START_NONE);
    CHECK_EQ(static_cast<unsigned>(chainSegment.pageStarts[2]), 0x0000u);
    CHECK_EQ(static_cast<unsigned>(chainSegment.pageStarts[3]), 0x0100u);

    // Encoded chain words before loading carry exact bit fields/links.
    const uint64_t word0 = dataSegment.readSlot64(0x0000);
    CHECK(!chain64IsBind(word0));
    const Chain64RebaseFields r0 = chain64DecodeRebase(word0);
    CHECK_EQ(r0.target, 0x100001234ULL);
    CHECK_EQ(static_cast<unsigned>(r0.next), 16u);

    const uint64_t wordR2 = dataSegment.readSlot64(0x0040);
    const Chain64RebaseFields r2 = chain64DecodeRebase(wordR2);
    CHECK_EQ(r2.target, 0x100006100ULL);
    CHECK_EQ(static_cast<unsigned>(r2.next), 16u);

    const uint64_t printfWord = dataSegment.readSlot64(0x0080);
    CHECK(chain64IsBind(printfWord));
    const Chain64BindFields b0 = chain64DecodeBind(printfWord);
    CHECK_EQ(b0.ordinal, 0u);
    CHECK_EQ(static_cast<unsigned>(b0.addend), 0u);
    CHECK_EQ(static_cast<unsigned>(b0.next), 0u); // tail of page 0 chain

    const uint64_t mallocWord = dataSegment.readSlot64(0x2000);
    const Chain64BindFields bMalloc = chain64DecodeBind(mallocWord);
    CHECK_EQ(bMalloc.ordinal, 1u);
    CHECK_EQ(static_cast<unsigned>(bMalloc.addend), 4u);
    CHECK_EQ(static_cast<unsigned>(bMalloc.next), 128u);

    const uint64_t lastWord = dataSegment.readSlot64(0x23F8);
    const Chain64BindFields bFree = chain64DecodeBind(lastWord);
    CHECK_EQ(bFree.ordinal, 2u);
    CHECK_EQ(static_cast<unsigned>(bFree.next), 0u);

    // Empty page 1 and an unrelated slot stay zero before patching.
    CHECK_EQ(dataSegment.readSlot64(0x1000), 0ULL);
    CHECK_EQ(dataSegment.readSlot64(0x1FF8), 0ULL);
    CHECK_EQ(dataSegment.readSlot64(0x0100), 0ULL);

    CHECK_EQ(validateChainedLayout(fixture.image, fixture.blob), 7u);

    ResolveImportFn resolver = makeMapResolver(fixture);
    LoadReport report =
        loadChainedFixups(fixture.image, fixture.blob, kSlide, resolver);

    CHECK_EQ(report.rebaseCount, 4u);
    CHECK_EQ(report.bindCount, 3u);
    CHECK_EQ(report.fixups.size(), 7u);
    CHECK_EQ(report.slide, kSlide);

    for (const ExpectedSlot& expected : expectedMixedSlots()) {
        const uint64_t actual = dataSegment.readSlot64(expected.segmentOffset);
        CHECK_EQ(actual, expected.expected);
    }

    // The empty page and an untouched non-chain slot remain untouched.
    CHECK_EQ(dataSegment.readSlot64(0x1000), 0ULL);
    CHECK_EQ(dataSegment.readSlot64(0x1FF8), 0ULL);
    CHECK_EQ(dataSegment.readSlot64(0x0100), 0ULL);

    // Report records agree with the patched slots.
    for (const AppliedFixup& fixup : report.fixups) {
        CHECK_EQ(fixup.segmentIndex, 1u);
        CHECK_EQ(dataSegment.readSlot64(fixup.slotOffsetInSegment),
                 fixup.patchedValue);
        if (fixup.isBind) {
            CHECK(fixup.ordinal < fixture.blob.imports.size());
        }
    }
}

MC_TEST("loader.slide_zero_keeps_link_addresses") {
    MixedFixture fixture = makeMixedFixture();
    ResolveImportFn resolver = makeMapResolver(fixture);
    LoadReport report =
        loadChainedFixups(fixture.image, fixture.blob, 0, resolver);
    CHECK_EQ(report.rebaseCount, 4u);
    SegmentImage& dataSegment = fixture.image.segment(1);
    CHECK_EQ(dataSegment.readSlot64(0x0000), 0x100001234ULL);
    CHECK_EQ(dataSegment.readSlot64(0x0040), 0x100006100ULL);
    CHECK_EQ(dataSegment.readSlot64(0x2200), 0x100007000ULL);
    CHECK_EQ(dataSegment.readSlot64(0x3100), 0x100001800ULL);
}

MC_TEST("loader.ptr64_offset_format_math") {
    {
        OffsetFixture fixture = makeOffsetFixture();
        ResolveImportFn resolver = [&fixture](const ImportRecord& imp, uint32_t,
                                              uint8_t) {
            return fixture.symbols.at(imp.name);
        };
        LoadOptions options;
        options.slide = 0x5000;
        options.imageLinkBase = 0;
        LoadReport report =
            loadChainedFixups(fixture.image, fixture.blob, 0x5000, resolver, options);
        CHECK_EQ(report.rebaseCount, 1u);
        CHECK_EQ(report.bindCount, 1u);
        const SegmentImage& segment = fixture.image.segment(0);
        CHECK_EQ(segment.readSlot64(0x000), 0x5A00ULL); // 0xA00 + slide 0x5000
        CHECK_EQ(segment.readSlot64(0x100), 0x20002ULL); // symbol + addend 2
        CHECK_EQ(segment.readSlot64(0x1000), 0ULL); // empty page
    }
    {
        OffsetFixture fixture = makeOffsetFixture();
        ResolveImportFn resolver = [&fixture](const ImportRecord& imp, uint32_t,
                                              uint8_t) {
            return fixture.symbols.at(imp.name);
        };
        LoadOptions options;
        options.imageLinkBase = 0x100000000ULL;
        LoadReport report =
            loadChainedFixups(fixture.image, fixture.blob, 0x5000, resolver, options);
        CHECK_EQ(report.rebaseCount, 1u);
        const SegmentImage& segment = fixture.image.segment(0);
        CHECK_EQ(segment.readSlot64(0x000), 0x100005A00ULL);
    }
}

MC_TEST("loader.next_link_out_of_page_safely_rejected") {
    MixedFixture fixture = makeMixedFixture();
    SegmentImage& dataSegment = fixture.image.segment(1);

    // Corrupt the first rebase word's 12-bit next field to max stride.
    const uint64_t firstWord = dataSegment.readSlot64(0x0000);
    Chain64RebaseFields corrupted = chain64DecodeRebase(firstWord);
    corrupted.next = CHAIN64_NEXT_MAX;
    dataSegment.writeSlot64(0x0000, chain64PackRebase(corrupted));

    CHECK_THROWS_ERROR(validateChainedLayout(fixture.image, fixture.blob));

    ResolveImportFn resolver = makeMapResolver(fixture);
    CHECK_THROWS_ERROR(
        loadChainedFixups(fixture.image, fixture.blob, kSlide, resolver));

    // Validation precedes mutation: untouched chain words keep their links.
    const uint64_t r2Word = dataSegment.readSlot64(0x0040);
    CHECK_EQ(static_cast<unsigned>(chain64DecodeRebase(r2Word).next), 16u);
    const uint64_t printfWord = dataSegment.readSlot64(0x0080);
    const Chain64BindFields printfDecoded = chain64DecodeBind(printfWord);
    CHECK_EQ(printfDecoded.ordinal, 0u);
    CHECK_EQ(static_cast<unsigned>(printfDecoded.next), 0u);
}

MC_TEST("loader.out_of_range_ordinal_rejected") {
    MixedFixture fixture = makeMixedFixture();
    SegmentImage& dataSegment = fixture.image.segment(1);

    const uint64_t mallocWord = dataSegment.readSlot64(0x2000);
    Chain64BindFields corrupted = chain64DecodeBind(mallocWord);
    corrupted.ordinal = CHAIN64_ORDINAL_MAX;
    dataSegment.writeSlot64(0x2000, chain64PackBind(corrupted));

    ResolveImportFn resolver = makeMapResolver(fixture);
    CHECK_THROWS_ERROR(
        loadChainedFixups(fixture.image, fixture.blob, kSlide, resolver));
}

MC_TEST("loader.resolver_exception_propagates_without_partial_patch") {
    MixedFixture fixture = makeMixedFixture();
    ResolveImportFn failingResolver = [](const ImportRecord&, uint32_t, uint8_t)
        -> uint64_t {
        throw Error("resolver cannot satisfy symbol");
    };

    CHECK_THROWS_ERROR(
        loadChainedFixups(fixture.image, fixture.blob, kSlide, failingResolver));

    // Phase 1 validates/plans before any write: chain words remain intact.
    const SegmentImage& dataSegment = fixture.image.segment(1);
    const uint64_t firstWord = dataSegment.readSlot64(0x0000);
    CHECK(!chain64IsBind(firstWord));
    CHECK_EQ(chain64DecodeRebase(firstWord).target, 0x100001234ULL);
}

MC_TEST("loader.empty_resolver_rejected") {
    MixedFixture fixture = makeMixedFixture();
    CHECK_THROWS_ERROR(loadChainedFixups(
        fixture.image, fixture.blob, kSlide, ResolveImportFn{}));
}

MC_TEST("loader.segment_index_mismatch_rejected") {
    MixedFixture fixture = makeMixedFixture();
    // A one-segment image cannot host a blob whose segment table has two
    // entries with chain data at index 1.
    MemoryImage smaller;
    std::vector<uint8_t> dataBytes(4u * 0x1000u, 0);
    smaller.addSegment("__DATA", 0x100004000ULL, std::move(dataBytes));
    ResolveImportFn resolver = makeMapResolver(fixture);
    CHECK_THROWS_ERROR(
        loadChainedFixups(smaller, fixture.blob, kSlide, resolver));
}
