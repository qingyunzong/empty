#include "hammer2/diff.hpp"

#include <algorithm>
#include <unordered_set>

namespace hammer2 {

DiffResult IncrementalDiffScanner::diff(const BlockRef& root_a, const BlockRef& root_b) {
    DiffResult result;
    node_accesses_ = 0;
    added_blocks_.clear();
    released_blocks_.clear();

    diff_nodes(root_a, root_b, result);

    std::sort(result.changed_keys.begin(), result.changed_keys.end());
    result.changed_keys.erase(
        std::unique(result.changed_keys.begin(), result.changed_keys.end()),
        result.changed_keys.end());

    result.added_blocks.reserve(added_blocks_.size());
    for (const auto& entry : added_blocks_) {
        result.added_blocks.push_back(entry.second);
    }
    std::sort(result.added_blocks.begin(), result.added_blocks.end(),
              [](const BlockRef& left, const BlockRef& right) {
                  return left.offset < right.offset;
              });

    result.released_blocks.reserve(released_blocks_.size());
    for (const auto& entry : released_blocks_) {
        result.released_blocks.push_back(entry.second);
    }
    std::sort(result.released_blocks.begin(), result.released_blocks.end(),
              [](const BlockRef& left, const BlockRef& right) {
                  return left.offset < right.offset;
              });

    result.node_accesses = node_accesses_;
    return result;
}

void IncrementalDiffScanner::diff_nodes(const BlockRef& ref_a,
                                        const BlockRef& ref_b,
                                        DiffResult& result) {
    if (ref_a.same_merkle_identity(ref_b)) {
        ++result.pruned_subtrees;
        return;
    }

    ++result.compared_node_pairs;
    const Node node_a = read_node(ref_a);
    const Node node_b = read_node(ref_b);
    remember_block(ref_b, true, result);
    remember_block(ref_a, false, result);

    if (node_a.kind == NodeKind::Leaf && node_b.kind == NodeKind::Leaf) {
        diff_leaf_entries(node_a, node_b, result);
        return;
    }

    const bool aligned_internal =
        node_a.kind == NodeKind::Internal && node_b.kind == NodeKind::Internal &&
        node_a.keys.size() == node_b.keys.size() &&
        node_a.children.size() == node_b.children.size() &&
        node_a.keys == node_b.keys;

    if (aligned_internal) {
        for (std::size_t index = 0; index < node_a.children.size(); ++index) {
            diff_nodes(node_a.children[index], node_b.children[index], result);
        }
        return;
    }

    result.structurally_aligned = false;
    std::vector<BlockRef> refs_a;
    std::vector<BlockRef> refs_b;
    std::vector<KeyValue> entries_a;
    std::vector<KeyValue> entries_b;
    enumerate_subtree(ref_a, &entries_a, &refs_a);
    enumerate_subtree(ref_b, &entries_b, &refs_b);

    std::unordered_map<std::uint64_t, BlockRef> common_a;
    common_a.reserve(refs_a.size() * 2U + 1U);
    for (const BlockRef& ref : refs_a) {
        common_a.emplace(ref.offset, ref);
    }
    std::unordered_set<std::uint64_t> common_b_offsets;
    common_b_offsets.reserve(refs_b.size() * 2U + 1U);
    for (const BlockRef& ref_b_side : refs_b) {
        const auto it = common_a.find(ref_b_side.offset);
        if (it != common_a.end() && it->second == ref_b_side) {
            common_b_offsets.insert(ref_b_side.offset);
        } else {
            remember_block(ref_b_side, true, result);
        }
    }
    for (const BlockRef& ref_a_side : refs_a) {
        if (common_b_offsets.find(ref_a_side.offset) == common_b_offsets.end()) {
            remember_block(ref_a_side, false, result);
        }
    }

    std::sort(entries_a.begin(), entries_a.end(),
              [](const KeyValue& left, const KeyValue& right) {
                  return left.first < right.first;
              });
    std::sort(entries_b.begin(), entries_b.end(),
              [](const KeyValue& left, const KeyValue& right) {
                  return left.first < right.first;
              });

    std::size_t index_a = 0;
    std::size_t index_b = 0;
    while (index_a < entries_a.size() || index_b < entries_b.size()) {
        if (index_b == entries_b.size() ||
            (index_a < entries_a.size() && entries_a[index_a].first < entries_b[index_b].first)) {
            result.changed_keys.push_back(entries_a[index_a].first);
            ++index_a;
        } else if (index_a == entries_a.size() ||
                   entries_b[index_b].first < entries_a[index_a].first) {
            result.changed_keys.push_back(entries_b[index_b].first);
            ++index_b;
        } else {
            if (entries_a[index_a].second != entries_b[index_b].second) {
                result.changed_keys.push_back(entries_a[index_a].first);
            }
            ++index_a;
            ++index_b;
        }
    }
}

void IncrementalDiffScanner::diff_leaf_entries(const Node& node_a,
                                               const Node& node_b,
                                               DiffResult& result) {
    std::size_t index_a = 0;
    std::size_t index_b = 0;
    while (index_a < node_a.keys.size() || index_b < node_b.keys.size()) {
        if (index_b == node_b.keys.size() ||
            (index_a < node_a.keys.size() && node_a.keys[index_a] < node_b.keys[index_b])) {
            result.changed_keys.push_back(node_a.keys[index_a]);
            ++index_a;
        } else if (index_a == node_a.keys.size() ||
                   node_b.keys[index_b] < node_a.keys[index_a]) {
            result.changed_keys.push_back(node_b.keys[index_b]);
            ++index_b;
        } else {
            if (node_a.values[index_a] != node_b.values[index_b]) {
                result.changed_keys.push_back(node_a.keys[index_a]);
            }
            ++index_a;
            ++index_b;
        }
    }
}

void IncrementalDiffScanner::enumerate_subtree(const BlockRef& root,
                                                std::vector<KeyValue>* leaf_entries,
                                                std::vector<BlockRef>* refs) {
    std::vector<BlockRef> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        const BlockRef ref = stack.back();
        stack.pop_back();
        const Node node = read_node(ref);
        if (refs != nullptr) {
            refs->push_back(ref);
        }
        if (node.kind == NodeKind::Leaf) {
            if (leaf_entries != nullptr) {
                for (std::size_t index = 0; index < node.keys.size(); ++index) {
                    leaf_entries->emplace_back(node.keys[index], node.values[index]);
                }
            }
        } else {
            for (const BlockRef& child : node.children) {
                stack.push_back(child);
            }
        }
    }
}

void IncrementalDiffScanner::remember_block(const BlockRef& ref,
                                              bool added,
                                              DiffResult& result) {
    (void)result;
    if (added) {
        added_blocks_.emplace(ref.offset, ref);
    } else {
        released_blocks_.emplace(ref.offset, ref);
    }
}

Node IncrementalDiffScanner::read_node(const BlockRef& ref) {
    ++node_accesses_;
    return load_verified_node(store_, ref);
}

} // namespace hammer2
