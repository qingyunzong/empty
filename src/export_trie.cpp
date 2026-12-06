#include "machochain/export_trie.hpp"

#include <algorithm>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "machochain/byteio.hpp"
#include "machochain/error.hpp"

namespace machochain {

namespace {

std::vector<uint8_t> encodeTerminalInfo(const ExportInfo& info) {
    if ((info.flags & ~EXPORT_SYMBOL_FLAGS_VALID_MASK) != 0) {
        throw Error("export symbol has unknown flag bits");
    }
    if ((info.flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) > EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE) {
        throw Error("export symbol has invalid kind");
    }

    ByteWriter writer;
    writer.uleb128(static_cast<uint64_t>(info.flags));
    if ((info.flags & EXPORT_SYMBOL_FLAGS_REEXPORT) != 0) {
        writer.uleb128(static_cast<uint64_t>(info.reexportLibOrdinal));
        const std::string& forwarded =
            info.reexportName.empty() ? info.name : info.reexportName;
        writer.cString(forwarded);
    } else if ((info.flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) != 0) {
        writer.uleb128(info.stubOffset);
        writer.uleb128(info.resolverOffset);
    } else {
        writer.uleb128(info.address);
    }
    return writer.take();
}

} // namespace

// ---------------------------------------------------------------------------
// Builder
// ---------------------------------------------------------------------------

struct ExportTrieBuilder::Node {
    std::string edge;
    std::vector<std::unique_ptr<Node>> children;
    std::optional<ExportInfo> terminal;
};

ExportTrieBuilder::ExportTrieBuilder() = default;
ExportTrieBuilder::~ExportTrieBuilder() = default;

ExportTrieBuilder::Node& ExportTrieBuilder::root() {
    if (!root_) {
        root_ = std::make_unique<Node>();
    }
    return *root_;
}

const ExportTrieBuilder::Node& ExportTrieBuilder::root() const {
    if (!root_) {
        throw Error("ExportTrieBuilder has no root");
    }
    return *root_;
}

std::size_t ExportTrieBuilder::size() const { return count_; }

namespace {

void sortChildren(ExportTrieBuilder::Node& node) {
    std::sort(node.children.begin(), node.children.end(),
              [](const std::unique_ptr<ExportTrieBuilder::Node>& lhs,
                 const std::unique_ptr<ExportTrieBuilder::Node>& rhs) {
                  return lhs->edge < rhs->edge;
              });
}

void sortTree(ExportTrieBuilder::Node& node) {
    for (auto& child : node.children) {
        sortTree(*child);
    }
    sortChildren(node);
}

void insertInto(ExportTrieBuilder::Node& node, std::string_view remaining,
                 ExportInfo& info) {
    if (remaining.empty()) {
        if (node.terminal.has_value()) {
            throw Error("duplicate export symbol: " + info.name);
        }
        node.terminal = std::move(info);
        return;
    }

    for (auto& child : node.children) {
        if (child->edge.empty() || child->edge[0] != remaining[0]) {
            continue;
        }

        std::size_t common = 0;
        const std::size_t limit = std::min(child->edge.size(), remaining.size());
        while (common < limit && child->edge[common] == remaining[common]) {
            ++common;
        }

        if (common == child->edge.size()) {
            // The whole existing edge is a prefix of the remaining name.
            insertInto(*child, remaining.substr(common), info);
            return;
        }

        // Partial edge overlap: split the edge at the common prefix.
        std::unique_ptr<ExportTrieBuilder::Node> oldChild = std::move(child);
        auto middle = std::make_unique<ExportTrieBuilder::Node>();
        middle->edge = oldChild->edge.substr(0, common);
        oldChild->edge = oldChild->edge.substr(common);
        middle->children.push_back(std::move(oldChild));

        child = std::move(middle);
        ExportTrieBuilder::Node& middleNode = *child;
        const std::string suffix(remaining.substr(common));
        if (suffix.empty()) {
            middleNode.terminal = std::move(info);
        } else {
            insertInto(middleNode, suffix, info);
        }
        return;
    }

    auto leaf = std::make_unique<ExportTrieBuilder::Node>();
    leaf->edge = std::string(remaining);
    leaf->terminal = std::move(info);
    node.children.push_back(std::move(leaf));
}

} // namespace

void ExportTrieBuilder::add(ExportInfo info) {
    if (info.name.empty()) {
        throw Error("export symbol name must not be empty");
    }
    encodeTerminalInfo(info); // validates flags early
    insertInto(root(), std::string_view(info.name), info);
    ++count_;
}

std::vector<uint8_t> ExportTrieBuilder::serialize() const {
    if (!root_) {
        // An empty trie is a single root node with terminalSize 0 and
        // childCount 0: bytes {0x00, 0x00}.
        return std::vector<uint8_t>{0x00, 0x00};
    }

    Node& mutableRoot = const_cast<Node&>(*root_);
    sortTree(mutableRoot);

    // Pre-order node table.
    std::vector<Node*> order;
    std::unordered_map<const Node*, std::size_t> indexOf;
    std::function<void(Node*)> collect = [&](Node* node) {
        indexOf.emplace(node, order.size());
        order.push_back(node);
        for (const auto& child : node->children) {
            collect(child.get());
        }
    };
    collect(&mutableRoot);

    const std::size_t nodeCount = order.size();
    std::vector<std::vector<std::size_t>> childIndices(nodeCount);
    std::vector<std::size_t> fixedSize(nodeCount, 0);
    std::vector<std::vector<uint8_t>> terminalBytes(nodeCount);

    for (std::size_t i = 0; i < nodeCount; ++i) {
        const Node* node = order[i];
        if (node->terminal.has_value()) {
            terminalBytes[i] = encodeTerminalInfo(*node->terminal);
        }
        std::size_t size = uleb128Size(static_cast<uint64_t>(terminalBytes[i].size()));
        size += terminalBytes[i].size();
        size += uleb128Size(static_cast<uint64_t>(node->children.size()));
        for (const auto& child : node->children) {
            childIndices[i].push_back(indexOf.at(child.get()));
            size += child->edge.size() + 1u; // edge C string including NUL
        }
        fixedSize[i] = size;
    }

    // Offset layout fixed point: a node's size depends on the ULEB widths of
    // its children's offsets, which are assigned in pre-order. Iterate from
    // minimal (1-byte) offset encodings until the layout is stable.
    std::vector<std::size_t> previousOffsets(nodeCount, 0);
    std::vector<std::size_t> offsets(nodeCount, 0);
    for (int iteration = 0; iteration < 16; ++iteration) {
        std::size_t cursor = 0;
        for (std::size_t i = 0; i < nodeCount; ++i) {
            offsets[i] = cursor;
            std::size_t size = fixedSize[i];
            for (std::size_t childIndex : childIndices[i]) {
                size += uleb128Size(static_cast<uint64_t>(previousOffsets[childIndex]));
            }
            cursor += size;
        }
        if (offsets == previousOffsets) {
            break;
        }
        previousOffsets = offsets;
        if (iteration == 15) {
            throw Error("export trie offset layout did not converge");
        }
    }

    ByteWriter writer;
    for (std::size_t i = 0; i < nodeCount; ++i) {
        const Node* node = order[i];
        writer.uleb128(static_cast<uint64_t>(terminalBytes[i].size()));
        if (!terminalBytes[i].empty()) {
            writer.writeBytes(terminalBytes[i]);
        }
        writer.uleb128(static_cast<uint64_t>(node->children.size()));
        for (std::size_t childPosition = 0; childPosition < node->children.size();
             ++childPosition) {
            const Node* child = node->children[childPosition].get();
            writer.cString(child->edge);
            const std::size_t childIndex = childIndices[i][childPosition];
            writer.uleb128(static_cast<uint64_t>(offsets[childIndex]));
        }
    }
    return writer.take();
}

std::vector<uint8_t> buildExportTrieBlob(const std::vector<ExportInfo>& exports) {
    ExportTrieBuilder builder;
    for (const ExportInfo& info : exports) {
        builder.add(info);
    }
    return builder.serialize();
}

// ---------------------------------------------------------------------------
// Parser / query
// ---------------------------------------------------------------------------

struct ExportTrie::ParsedNode {
    std::string edge;
    std::optional<ExportInfo> terminal;
    std::vector<std::unique_ptr<ParsedNode>> children;
    std::size_t offset = 0;
};

ExportTrie::ExportTrie() = default;
ExportTrie::~ExportTrie() = default;

ExportTrie::ExportTrie(std::unique_ptr<ParsedNode> root,
                       std::vector<ExportInfo> exports)
    : root_(std::move(root)), exports_(std::move(exports)) {}

namespace {

struct TrieParseContext {
    ByteSpan blob;
    std::unordered_set<std::size_t> visitedOffsets;
    unsigned depth = 0;
};

std::unique_ptr<ExportTrie::ParsedNode> parseTrieNode(TrieParseContext& context,
                                                     std::size_t offset,
                                                     std::string edgeLabel) {
    if (offset >= context.blob.size()) {
        throw Error("export trie child node offset is outside the blob");
    }
    if (!context.visitedOffsets.insert(offset).second) {
        throw Error("export trie contains a cyclic or shared node offset");
    }
    if (context.depth >= 100000u) {
        throw Error("export trie nesting depth exceeds safety limit");
    }
    ++context.depth;
    struct DepthGuard {
        unsigned& depth;
        ~DepthGuard() { --depth; }
    } guard{context.depth};

    ByteReader reader(context.blob.data() + offset, context.blob.size() - offset);
    auto node = std::make_unique<ExportTrie::ParsedNode>();
    node->offset = offset;
    node->edge = std::move(edgeLabel);

    const uint64_t terminalSize = reader.uleb128();
    const std::size_t terminalStart = reader.offset();
    if (terminalSize > static_cast<uint64_t>(reader.remaining())) {
        throw Error("export trie terminal info exceeds its node bytes");
    }
    if (terminalSize != 0) {
        ByteReader terminalReader =
            reader.subReader(terminalStart, static_cast<std::size_t>(terminalSize));
        ExportInfo info;
        info.flags = static_cast<uint32_t>(terminalReader.uleb128());
        if ((info.flags & ~EXPORT_SYMBOL_FLAGS_VALID_MASK) != 0) {
            throw Error("export trie terminal has unknown flag bits");
        }
        if ((info.flags & EXPORT_SYMBOL_FLAGS_KIND_MASK) >
            EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE) {
            throw Error("export trie terminal has invalid symbol kind");
        }

        if ((info.flags & EXPORT_SYMBOL_FLAGS_REEXPORT) != 0) {
            info.reexportLibOrdinal =
                static_cast<uint32_t>(terminalReader.uleb128());
            info.reexportName = std::string(terminalReader.cString());
        } else if ((info.flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) != 0) {
            info.stubOffset = terminalReader.uleb128();
            info.resolverOffset = terminalReader.uleb128();
        } else {
            info.address = terminalReader.uleb128();
        }
        if (terminalReader.remaining() != 0) {
            throw Error("trailing bytes inside export trie terminal info");
        }
        node->terminal = std::move(info);
    }
    reader.seek(terminalStart + static_cast<std::size_t>(terminalSize));

    const uint64_t childCount = reader.uleb128();
    // Every child occupies at least one NUL-terminated edge byte plus one
    // offset byte. This rejects implausible counts before allocating.
    if (childCount > static_cast<uint64_t>(reader.remaining()) / 2u) {
        throw Error("export trie child count is inconsistent with remaining bytes");
    }
    node->children.reserve(static_cast<std::size_t>(childCount));
    for (uint64_t i = 0; i < childCount; ++i) {
        std::string edge = std::string(reader.cString());
        if (edge.empty()) {
            throw Error("export trie edge label must not be empty");
        }
        const uint64_t childOffset = reader.uleb128();
        if (childOffset >= context.blob.size()) {
            throw Error("export trie child offset is outside the blob");
        }
        node->children.push_back(
            parseTrieNode(context, static_cast<std::size_t>(childOffset), std::move(edge)));
    }
    return node;
}

void collectExports(const ExportTrie::ParsedNode& node, const std::string& prefix,
                    std::vector<ExportInfo>& output) {
    if (node.terminal.has_value()) {
        ExportInfo info = *node.terminal;
        info.name = prefix;
        output.push_back(std::move(info));
    }
    for (const auto& child : node.children) {
        std::string childPrefix = prefix;
        childPrefix += child->edge;
        collectExports(*child, childPrefix, output);
    }
}

void verifyNode(const ExportTrie::ParsedNode& node, unsigned& depth) {
    if (++depth > 100000u) {
        throw Error("export trie nesting depth exceeds safety limit");
    }
    for (const auto& child : node.children) {
        if (child->offset == node.offset && child->edge.empty()) {
            throw Error("export trie self-referential node");
        }
        verifyNode(*child, depth);
    }
    --depth;
}

} // namespace

ExportTrie ExportTrie::parse(ByteSpan blob) {
    if (blob.empty()) {
        throw Error("export trie blob is empty");
    }
    TrieParseContext context{blob, {}, 0};
    std::unique_ptr<ParsedNode> root = parseTrieNode(context, 0, std::string());

    std::vector<ExportInfo> exports;
    collectExports(*root, std::string(), exports);
    return ExportTrie(std::move(root), std::move(exports));
}

ExportTrie ExportTrie::parse(const std::vector<uint8_t>& blob) {
    return parse(ByteSpan(blob.data(), blob.size()));
}

std::optional<ExportInfo> ExportTrie::lookup(std::string_view name) const {
    if (!root_) {
        throw Error("ExportTrie has no parsed root");
    }

    const ParsedNode* node = root_.get();
    std::string_view remaining = name;

    while (true) {
        if (remaining.empty()) {
            if (!node->terminal.has_value()) {
                return std::nullopt;
            }
            ExportInfo result = *node->terminal;
            result.name = std::string(name);
            return result;
        }

        const ParsedNode* best = nullptr;
        std::size_t bestLength = 0;
        for (const auto& child : node->children) {
            const std::string& edge = child->edge;
            if (edge.size() <= remaining.size() &&
                remaining.compare(0, edge.size(), edge) == 0 &&
                edge.size() > bestLength) {
                best = child.get();
                bestLength = edge.size();
            }
        }
        if (best == nullptr) {
            return std::nullopt;
        }
        node = best;
        remaining.remove_prefix(bestLength);
    }
}

std::vector<ExportInfo> ExportTrie::enumerate() const {
    return exports_;
}

void ExportTrie::verify() const {
    if (!root_) {
        throw Error("ExportTrie has no parsed root");
    }
    unsigned depth = 0;
    verifyNode(*root_, depth);
}

} // namespace machochain
