// End-to-end showcase of the machochain library: builds a mixed
// Rebase/Bind chain image spanning multiple pages with an empty page,
// serializes the LC_DYLD_CHAINED_FIXUPS payload, builds an Export Trie
// with common prefixes and a re-export, then loads and queries everything.
//
// Build: cmake --build <build> --target mc_demo && ./mc_demo

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "machochain/machochain.hpp"

using namespace machochain;

int main() {
    // ---- Memory image: __TEXT target space + __DATA chain segment ----
    MemoryImage image;
    image.addSegment("__TEXT", 0x100000000ULL, std::vector<uint8_t>(0x2000, 0));
    image.addSegment("__DATA", 0x100004000ULL, std::vector<uint8_t>(4u * 0x1000u, 0));

    ChainFixupsModel model;
    model.imports.push_back(ImportRecord{"printf", 1, false, 0});
    model.imports.push_back(ImportRecord{"malloc", 1, false, 0});

    SegmentChainPlan data;
    data.imageSegmentIndex = 1;
    data.format = ChainPtrFormat::Ptr64;
    data.pageSize = 0x1000;
    data.pageCount = 4; // page 1 has no fixups (START_NONE)

    ChainSitePlan rebaseToText;
    rebaseToText.pageIndex = 0;
    rebaseToText.offsetInPage = 0x000;
    rebaseToText.target = 0x100001234ULL;

    ChainSitePlan bindPrintf;
    bindPrintf.pageIndex = 0;
    bindPrintf.offsetInPage = 0x080;
    bindPrintf.bind = true;
    bindPrintf.ordinal = 0;

    ChainSitePlan bindMalloc;
    bindMalloc.pageIndex = 2;
    bindMalloc.offsetInPage = 0x000;
    bindMalloc.bind = true;
    bindMalloc.ordinal = 1;
    bindMalloc.addend = 4;

    ChainSitePlan rebasePage3;
    rebasePage3.pageIndex = 3;
    rebasePage3.offsetInPage = 0x100;
    rebasePage3.target = 0x100001800ULL;

    data.sites = {rebaseToText, bindPrintf, bindMalloc, rebasePage3};
    model.segments.push_back(data);

    encodeChainedSites(image, model);
    const std::vector<uint8_t> fixupsBlob = writeChainFixupsBlob(model);
    ChainBlob parsed = parseChainFixupsBlob(fixupsBlob);

    const uint64_t slide = 0x1234000ULL;
    std::map<std::string, uint64_t> resolved = {
        {"printf", 0x1000000000ULL},
        {"malloc", 0x100010000ULL},
    };
    ResolveImportFn resolver = [&](const ImportRecord& imp, uint32_t, uint8_t) {
        return resolved.at(imp.name);
    };

    LoadReport report = loadChainedFixups(image, parsed, slide, resolver);
    std::printf("chains applied: %zu rebases, %zu binds\n",
                report.rebaseCount, report.bindCount);
    const SegmentImage& dataSeg = image.segment(1);
    std::printf("  slot 0x0000 -> 0x%016llx (rebase + slide)\n",
                static_cast<unsigned long long>(dataSeg.readSlot64(0x0000)));
    std::printf("  slot 0x0080 -> 0x%016llx (printf)\n",
                static_cast<unsigned long long>(dataSeg.readSlot64(0x0080)));
    std::printf("  slot 0x2000 -> 0x%016llx (malloc + addend 4)\n",
                static_cast<unsigned long long>(dataSeg.readSlot64(0x2000)));
    std::printf("  slot 0x3100 -> 0x%016llx (page 3 rebase)\n",
                static_cast<unsigned long long>(dataSeg.readSlot64(0x3100)));

    // ---- Export Trie with shared prefixes and a re-export alias ----
    std::vector<ExportInfo> exports = {
        [] { ExportInfo e; e.name = "MyLibVersion"; e.address = 0x1000; return e; }(),
        [] { ExportInfo e; e.name = "MyLibInit"; e.address = 0x2000; return e; }(),
        [] { ExportInfo e; e.name = "MyLibInitShared"; e.address = 0x2100; return e; }(),
        [] { ExportInfo e; e.name = "MyLibReexport"; e.flags = EXPORT_SYMBOL_FLAGS_REEXPORT;
             e.reexportLibOrdinal = 2; e.reexportName = "libsystem_alias"; return e; }(),
    };
    const std::vector<uint8_t> trieBlob = buildExportTrieBlob(exports);
    ExportTrie trie = ExportTrie::parse(trieBlob);
    for (const ExportInfo& info : trie.enumerate()) {
        if ((info.flags & EXPORT_SYMBOL_FLAGS_REEXPORT) != 0) {
            std::printf("export %-18s -> re-export ordinal %u : %s\n",
                        info.name.c_str(), info.reexportLibOrdinal,
                        info.reexportName.c_str());
        } else {
            std::printf("export %-18s @ 0x%llx (flags 0x%x)\n", info.name.c_str(),
                        static_cast<unsigned long long>(info.address), info.flags);
        }
    }

    // ---- Malicious input is rejected, never silently mis-parsed ----
    ByteWriter evil;
    evil.uleb128(0);
    evil.uleb128(1);
    evil.cString("a");
    evil.uleb128(0); // child offset loops back to root
    try {
        ExportTrie::parse(evil.span());
        std::printf("ERROR: cyclic trie was not rejected\n");
        return 1;
    } catch (const Error& ex) {
        std::printf("malicious cyclic trie rejected: %s\n", ex.what());
    }

    std::printf("demo OK\n");
    return 0;
}
