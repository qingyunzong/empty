#pragma once

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "hammer2/blockref.hpp"
#include "hammer2/freemap.hpp"
#include "hammer2/store.hpp"

namespace hammer2 {

using Key = std::uint64_t;
using Value = std::uint64_t;
using KeyValue = std::pair<Key, Value>;

inline constexpr std::uint32_t kTreeNodeRadix = 14; // 16 KiB node blocks.
inline constexpr std::uint32_t kLeafMaxEntries = 128;
inline constexpr std::uint32_t kInternalMaxKeys = 64; // 65 child BlockRefs.

enum class NodeKind : std::uint8_t {
    Leaf = 1,
    Internal = 2
};

struct Node {
    NodeKind kind = NodeKind::Leaf;
    std::uint64_t tid = 0;
    std::vector<Key> keys;
    std::vector<Value> values;
    std::vector<BlockRef> children;
    BlockRef ref;
};

struct PutResult {
    BlockRef root;
    std::vector<BlockRef> replaced;
    std::uint64_t tid = 0;
};

Node decode_node(const std::vector<std::uint8_t>& block);
std::vector<std::uint8_t> encode_node(const Node& node);
Node load_verified_node(const BlockStore& store, const BlockRef& ref);

class MerkleTree {
public:
    MerkleTree(BlockStore& store, Freemap& freemap, std::uint64_t initial_tid = 1);

    BlockRef build(std::vector<KeyValue> entries);
    PutResult put(Key key, Value value);
    std::optional<Value> get(Key key) const;
    std::size_t depth_for_key(Key key) const;
    std::vector<std::uint64_t> collect_referenced_offsets(const BlockRef& root) const;
    std::vector<KeyValue> collect_leaf_entries(const BlockRef& root) const;

    Node load_node(const BlockRef& ref) const;
    BlockRef write_node(Node& node, std::uint64_t tid);

    const BlockRef& root() const noexcept { return root_; }
    void set_root(BlockRef root) { root_ = std::move(root); }
    std::uint64_t current_tid() const noexcept { return tid_; }

private:
    struct RecursiveUpdate {
        BlockRef primary;
        bool split = false;
        Key separator = 0;
        BlockRef secondary;
    };

    BlockRef build_range(const std::vector<KeyValue>& entries,
                         std::size_t begin,
                         std::size_t end);
    RecursiveUpdate update_recursive(const BlockRef& ref,
                                      Key key,
                                      Value value,
                                      std::uint64_t tid,
                                      std::vector<BlockRef>& replaced);
    RecursiveUpdate split_leaf(Node leaf, std::uint64_t tid);
    RecursiveUpdate split_internal(Node internal, std::uint64_t tid);

    BlockStore& store_;
    Freemap& freemap_;
    std::uint64_t tid_;
    BlockRef root_;
};

} // namespace hammer2
