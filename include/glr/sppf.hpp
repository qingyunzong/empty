#pragma once

#include <cstddef>
#include <functional>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace glr {

enum class SppfKind {
    Terminal,
    Nonterminal,
    Epsilon
};

struct PackedNode {
    int rule = -1;
    std::vector<int> children;
};

struct SppfNode {
    int symbol = -1;
    int left = 0;
    int right = 0;
    SppfKind kind = SppfKind::Nonterminal;
    std::vector<PackedNode> packs;
};

class Sppf {
public:
    int intern_terminal(int symbol, int position) {
        return intern(SppfKind::Terminal, symbol, position, position);
    }

    int intern_epsilon(int symbol, int position) {
        return intern(SppfKind::Epsilon, symbol, position, position);
    }

    int intern_nonterminal(int symbol, int left, int right) {
        return intern(SppfKind::Nonterminal, symbol, left, right);
    }

    int add_pack(int node_id, int rule, std::vector<int> children) {
        SppfNode& node = nodes_.at(static_cast<size_t>(node_id));
        for (const PackedNode& pack : node.packs) {
            if (pack.rule == rule && pack.children == children) {
                return node_id;
            }
        }
        node.packs.push_back(PackedNode{rule, std::move(children)});
        return node_id;
    }

    const SppfNode& node(int node_id) const {
        return nodes_.at(static_cast<size_t>(node_id));
    }

    SppfNode& node(int node_id) {
        return nodes_.at(static_cast<size_t>(node_id));
    }

    int node_count() const {
        return static_cast<int>(nodes_.size());
    }

    int packed_node_count() const {
        int total = 0;
        for (const SppfNode& node : nodes_) {
            total += static_cast<int>(node.packs.size());
        }
        return total;
    }

    const std::vector<SppfNode>& nodes() const {
        return nodes_;
    }

private:
    using NodeKey = std::tuple<SppfKind, int, int, int>;

    struct NodeKeyHash {
        std::size_t operator()(const NodeKey& key) const {
            std::size_t seed =
                std::hash<int>{}(static_cast<int>(std::get<0>(key)));
            seed ^= std::hash<int>{}(std::get<1>(key)) + 0x9e3779b9 +
                    (seed << 6) + (seed >> 2);
            seed ^= std::hash<int>{}(std::get<2>(key)) + 0x9e3779b9 +
                    (seed << 6) + (seed >> 2);
            seed ^= std::hash<int>{}(std::get<3>(key)) + 0x9e3779b9 +
                    (seed << 6) + (seed >> 2);
            return seed;
        }
    };

    int intern(SppfKind kind, int symbol, int left, int right) {
        NodeKey key{kind, symbol, left, right};
        auto found = index_.find(key);
        if (found != index_.end()) {
            return found->second;
        }
        int id = static_cast<int>(nodes_.size());
        nodes_.push_back(SppfNode{symbol, left, right, kind, {}});
        index_.emplace(std::move(key), id);
        return id;
    }

    std::vector<SppfNode> nodes_;
    std::unordered_map<NodeKey, int, NodeKeyHash> index_;
};

}  // namespace glr
