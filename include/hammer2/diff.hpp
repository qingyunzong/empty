#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "hammer2/blockref.hpp"
#include "hammer2/store.hpp"
#include "hammer2/tree.hpp"

namespace hammer2 {

struct DiffResult {
    std::vector<Key> changed_keys;
    std::vector<BlockRef> added_blocks;
    std::vector<BlockRef> released_blocks;

    std::uint64_t node_accesses = 0;
    std::uint64_t pruned_subtrees = 0;
    std::uint64_t compared_node_pairs = 0;
    bool structurally_aligned = true;
};

class IncrementalDiffScanner {
public:
    explicit IncrementalDiffScanner(BlockStore& store) : store_(store) {}

    DiffResult diff(const BlockRef& root_a, const BlockRef& root_b);
    std::uint64_t node_accesses() const noexcept { return node_accesses_; }
    void reset_statistics() noexcept { node_accesses_ = 0; }

private:
    void diff_nodes(const BlockRef& ref_a, const BlockRef& ref_b, DiffResult& result);
    void diff_leaf_entries(const Node& node_a, const Node& node_b, DiffResult& result);
    void enumerate_subtree(const BlockRef& root,
                           std::vector<KeyValue>* leaf_entries,
                           std::vector<BlockRef>* refs);
    void remember_block(const BlockRef& ref, bool added, DiffResult& result);
    Node read_node(const BlockRef& ref);

    BlockStore& store_;
    std::uint64_t node_accesses_ = 0;
    std::unordered_map<std::uint64_t, BlockRef> added_blocks_;
    std::unordered_map<std::uint64_t, BlockRef> released_blocks_;
};

} // namespace hammer2
