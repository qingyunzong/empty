#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "machochain/span.hpp"

namespace machochain {

// EXPORT_SYMBOL_FLAGS_* from mach-o/loader.h.
constexpr uint32_t EXPORT_SYMBOL_FLAGS_KIND_MASK = 0x03u;
constexpr uint32_t EXPORT_SYMBOL_FLAGS_KIND_REGULAR = 0x00u;
constexpr uint32_t EXPORT_SYMBOL_FLAGS_KIND_THREAD_LOCAL = 0x01u;
constexpr uint32_t EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE = 0x02u;
constexpr uint32_t EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION = 0x04u;
constexpr uint32_t EXPORT_SYMBOL_FLAGS_REEXPORT = 0x08u;
constexpr uint32_t EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER = 0x10u;
constexpr uint32_t EXPORT_SYMBOL_FLAGS_VALID_MASK =
    EXPORT_SYMBOL_FLAGS_KIND_MASK | EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION |
    EXPORT_SYMBOL_FLAGS_REEXPORT | EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER;

// Terminal payload of one exported symbol. Exactly one of the three payload
// shapes is meaningful according to `flags`:
//   regular/weak/tlv/absolute -> address (image-relative offset)
//   reexport                  -> reexportLibOrdinal + reexportName
//   stub+resolver             -> stubOffset + resolverOffset
struct ExportInfo {
    std::string name;
    uint32_t flags = EXPORT_SYMBOL_FLAGS_KIND_REGULAR;

    uint64_t address = 0; // regular symbol address offset

    uint32_t reexportLibOrdinal = 0;
    std::string reexportName; // forwarded symbol name; empty => same as name

    uint64_t stubOffset = 0;
    uint64_t resolverOffset = 0;
};

// Linker-side compressed prefix (radix) trie builder. Insert symbols with
// add(), then serialize() produces the exact LC_DYLD_EXPORTS_TRIE wire
// encoding (ULEB128 terminal info + prefix-compressed edge labels +
// ULEB128 absolute child node offsets).
class ExportTrieBuilder {
public:
    ExportTrieBuilder();
    ~ExportTrieBuilder();

    // Inserts one export (copied/moved by value). Shared prefixes are
    // compressed into edge labels and long labels are split when a later
    // symbol ends inside an edge. Throws Error on duplicate names.
    void add(ExportInfo info);

    std::size_t size() const;

    // Serializes the trie. Deterministic: children are emitted in sorted
    // edge-label order.
    std::vector<uint8_t> serialize() const;

    struct Node;

private:
    Node& root();
    const Node& root() const;

    std::unique_ptr<Node> root_;
    std::size_t count_ = 0;
};

// A parsed, fully validated export trie. Parsing is strict: truncated data,
// illegal ULEB128 overflow, out-of-bounds child offsets, cyclic or shared
// node offsets and runaway recursion all throw Error.
class ExportTrie {
public:
    ExportTrie();
    ~ExportTrie();

    static ExportTrie parse(ByteSpan blob);
    static ExportTrie parse(const std::vector<uint8_t>& blob);

    // Exact-name lookup. Returns std::nullopt when the name is not exported;
    // throws Error if the trie blob is structurally unsafe.
    std::optional<ExportInfo> lookup(std::string_view name) const;

    // Every exported symbol in lexicographic (DFS) order.
    std::vector<ExportInfo> enumerate() const;

    // Walks every reachable node and verifies bounds/acyclicity.
    void verify() const;

    std::size_t exportCount() const { return exports_.size(); }

    struct ParsedNode;

private:
    explicit ExportTrie(std::unique_ptr<ParsedNode> root,
                        std::vector<ExportInfo> exports);

    std::unique_ptr<ParsedNode> root_;
    std::vector<ExportInfo> exports_;
};

// Convenience: build a trie from a list and serialize it.
std::vector<uint8_t> buildExportTrieBlob(const std::vector<ExportInfo>& exports);

} // namespace machochain
