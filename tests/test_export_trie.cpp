#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "mc_test.hpp"
#include "machochain/byteio.hpp"
#include "machochain/export_trie.hpp"

using namespace machochain;

namespace {

ExportInfo regularSymbol(const std::string& name, uint64_t address,
                         uint32_t flags = EXPORT_SYMBOL_FLAGS_KIND_REGULAR) {
    ExportInfo info;
    info.name = name;
    info.flags = flags;
    info.address = address;
    return info;
}

void expectExportMatches(const ExportInfo& actual, const ExportInfo& expected) {
    CHECK_EQ(actual.flags, expected.flags);
    if ((expected.flags & EXPORT_SYMBOL_FLAGS_REEXPORT) != 0) {
        CHECK_EQ(actual.reexportLibOrdinal, expected.reexportLibOrdinal);
        CHECK_EQ(actual.reexportName, expected.reexportName);
    } else if ((expected.flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) != 0) {
        CHECK_EQ(actual.stubOffset, expected.stubOffset);
        CHECK_EQ(actual.resolverOffset, expected.resolverOffset);
    } else {
        CHECK_EQ(actual.address, expected.address);
    }
}

} // namespace

MC_TEST("trie.builder_common_prefixes_and_split_edges") {
    std::vector<ExportInfo> symbols = {
        regularSymbol("foo", 0x1000),
        regularSymbol("foobar", 0x2000),
        regularSymbol("foobaz", 0x3000),
        regularSymbol("bar", 0x4000),
        regularSymbol("foobarbaz", 0x5000),
    };

    for (bool reverseOrder : {false, true}) {
        ExportTrieBuilder builder;
        if (reverseOrder) {
            for (auto it = symbols.rbegin(); it != symbols.rend(); ++it) {
                builder.add(*it);
            }
        } else {
            for (const ExportInfo& info : symbols) {
                builder.add(info);
            }
        }
        CHECK_EQ(builder.size(), symbols.size());

        const std::vector<uint8_t> blob = builder.serialize();
        const ExportTrie trie = ExportTrie::parse(blob);
        trie.verify();
        CHECK_EQ(trie.exportCount(), symbols.size());

        for (const ExportInfo& expected : symbols) {
            const std::optional<ExportInfo> found = trie.lookup(expected.name);
            CHECK(found.has_value());
            CHECK_EQ(found->name, expected.name);
            expectExportMatches(*found, expected);
        }

        CHECK(!trie.lookup("fo").has_value());
        CHECK(!trie.lookup("fooba").has_value());
        CHECK(!trie.lookup("nonexistent").has_value());

        const std::vector<ExportInfo> all = trie.enumerate();
        std::vector<std::string> names;
        for (const ExportInfo& info : all) {
            names.push_back(info.name);
        }
        std::vector<std::string> sorted = names;
        std::sort(sorted.begin(), sorted.end());
        CHECK(names == sorted);
    }

    ExportTrieBuilder duplicateBuilder;
    duplicateBuilder.add(regularSymbol("dup", 1));
    CHECK_THROWS_ERROR(duplicateBuilder.add(regularSymbol("dup", 2)));
}

MC_TEST("trie.reexport_alias_weak_and_stub_terminals") {
    std::vector<ExportInfo> symbols;

    ExportInfo sameNameReexport;
    sameNameReexport.name = "reexport_same";
    sameNameReexport.flags = EXPORT_SYMBOL_FLAGS_REEXPORT;
    sameNameReexport.reexportLibOrdinal = 3;
    sameNameReexport.reexportName = "reexport_same";
    symbols.push_back(sameNameReexport);

    ExportInfo aliasReexport;
    aliasReexport.name = "exported_alias";
    aliasReexport.flags = EXPORT_SYMBOL_FLAGS_REEXPORT;
    aliasReexport.reexportLibOrdinal = 2;
    aliasReexport.reexportName = "internal_target_symbol";
    symbols.push_back(aliasReexport);

    symbols.push_back(regularSymbol("weak_function", 0x5000,
                                    EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION));
    symbols.push_back(regularSymbol("thread_local_var", 0x6000,
                                    EXPORT_SYMBOL_FLAGS_KIND_THREAD_LOCAL));
    symbols.push_back(regularSymbol("absolute_const", 0xDEADBEEF,
                                    EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE));

    ExportInfo stub;
    stub.name = "lazy_resolved_call";
    stub.flags = EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER;
    stub.stubOffset = 0x1234;
    stub.resolverOffset = 0x5678;
    symbols.push_back(stub);

    const std::vector<uint8_t> blob = buildExportTrieBlob(symbols);
    const ExportTrie trie = ExportTrie::parse(blob);

    for (const ExportInfo& expected : symbols) {
        const std::optional<ExportInfo> found = trie.lookup(expected.name);
        CHECK(found.has_value());
        expectExportMatches(*found, expected);
    }

    const std::optional<ExportInfo> alias = trie.lookup("exported_alias");
    CHECK(alias.has_value());
    CHECK_EQ(alias->reexportName, std::string("internal_target_symbol"));
    CHECK_EQ(static_cast<unsigned>(alias->reexportLibOrdinal), 2u);

    const std::optional<ExportInfo> weak = trie.lookup("weak_function");
    CHECK(weak.has_value());
    CHECK_EQ(weak->flags, EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION);
}

MC_TEST("trie.large_scale_prefix_tree") {
    constexpr std::size_t kCount = 4000;
    std::vector<ExportInfo> expected;
    expected.reserve(kCount);

    for (std::size_t i = 0; i < kCount; ++i) {
        ExportInfo info;
        info.name = "com.example.biglib.v1.group" + std::to_string(i % 32) +
                    ".func_" + std::to_string(i);

        if (i % 17 == 0) {
            info.flags = EXPORT_SYMBOL_FLAGS_REEXPORT;
            info.reexportLibOrdinal = static_cast<uint32_t>(1 + (i % 5));
            info.reexportName = "forwarded_target_" + std::to_string(i);
        } else if (i % 23 == 0) {
            info.flags = EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER;
            info.stubOffset = 0x10000 + i * 8;
            info.resolverOffset = 0x20000 + i * 8;
        } else if (i % 7 == 0) {
            info.flags = EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION;
            info.address = 0x100000 + i * 16;
        } else {
            info.flags = EXPORT_SYMBOL_FLAGS_KIND_REGULAR;
            info.address = 0x10000 + i * 8;
        }
        expected.push_back(info);
    }

    const std::vector<uint8_t> blob = buildExportTrieBlob(expected);
    CHECK(blob.size() > 1000);

    const ExportTrie trie = ExportTrie::parse(blob);
    trie.verify();
    CHECK_EQ(trie.exportCount(), kCount);

    for (const ExportInfo& wanted : expected) {
        const std::optional<ExportInfo> found = trie.lookup(wanted.name);
        CHECK(found.has_value());
        CHECK_EQ(found->name, wanted.name);
        expectExportMatches(*found, wanted);
    }

    CHECK(!trie.lookup("com.example.biglib.v1.group32.func_0").has_value());
    CHECK(!trie.lookup("com.example.biglib.v1.group0.func_999999").has_value());

    const std::vector<ExportInfo> all = trie.enumerate();
    CHECK_EQ(all.size(), kCount);
}

MC_TEST("trie.malicious_cyclic_node_offset_rejected") {
    ByteWriter writer;
    writer.uleb128(0); // root terminal size: no terminal
    writer.uleb128(1); // one child
    writer.cString("a");
    writer.uleb128(0); // child offset == root offset -> cycle
    const std::vector<uint8_t> blob = writer.take();
    CHECK_THROWS_ERROR(ExportTrie::parse(blob));
}

MC_TEST("trie.malicious_out_of_bounds_child_offset_rejected") {
    ByteWriter writer;
    writer.uleb128(0);
    writer.uleb128(1);
    writer.cString("a");
    writer.uleb128(0x100000ULL); // far beyond blob
    CHECK_THROWS_ERROR(ExportTrie::parse(writer.span()));

    ByteWriter exactEnd;
    exactEnd.uleb128(0);
    exactEnd.uleb128(1);
    exactEnd.cString("ab");
    exactEnd.uleb128(200); // beyond this tiny blob
    CHECK_THROWS_ERROR(ExportTrie::parse(exactEnd.span()));
}

MC_TEST("trie.malicious_uleb_overflow_rejected") {
    const std::vector<uint8_t> overflow = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                           0xFF, 0xFF, 0xFF, 0xFF, 0x02};
    CHECK_THROWS_ERROR(ExportTrie::parse(overflow));

    const std::vector<uint8_t> truncated = {0x80, 0x80};
    CHECK_THROWS_ERROR(ExportTrie::parse(truncated));

    ByteWriter impossibleCount;
    impossibleCount.uleb128(0);          // root terminal size
    impossibleCount.uleb128(UINT64_MAX); // absurd child count
    CHECK_THROWS_ERROR(ExportTrie::parse(impossibleCount.span()));
}

MC_TEST("trie.empty_and_single_symbol") {
    const std::vector<uint8_t> emptyBlob = ExportTrieBuilder().serialize();
    CHECK_EQ(emptyBlob.size(), 2u);
    const ExportTrie empty = ExportTrie::parse(emptyBlob);
    CHECK_EQ(empty.exportCount(), 0u);
    CHECK(!empty.lookup("anything").has_value());

    ExportTrieBuilder builder;
    builder.add(regularSymbol("only", 0x42));
    const ExportTrie single = ExportTrie::parse(builder.serialize());
    const std::optional<ExportInfo> found = single.lookup("only");
    CHECK(found.has_value());
    CHECK_EQ(found->address, 0x42ULL);
    CHECK(!single.lookup("onl").has_value());
}
