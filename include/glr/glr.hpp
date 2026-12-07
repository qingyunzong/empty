#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "grammar.hpp"
#include "lr.hpp"
#include "sppf.hpp"

namespace glr {

struct Token {
    int terminal = -1;
    std::string lexeme;

    Token() = default;
    explicit Token(int term) : terminal(term) {}
    Token(int term, std::string text)
        : terminal(term), lexeme(std::move(text)) {}
};

struct GssEdge {
    int from = -1;
    int to = -1;
    int symbol = -1;
    int sppf_node = -1;
};

struct GssNode {
    int state = -1;
    int level = 0;
    std::vector<int> outgoing;
};

struct GlrStats {
    int gss_nodes = 0;
    int gss_edges = 0;
    int sppf_nodes = 0;
    int packed_nodes = 0;
    int reduction_steps = 0;
};

struct ParseResult {
    bool accepted = false;
    int root = -1;
    GlrStats stats;
};

class GlrParser {
public:
    GlrParser(const Grammar& grammar, int start_symbol,
              TableKind kind = TableKind::Slr1)
        : table_(build_lr_table(grammar, start_symbol, kind)) {}

    explicit GlrParser(LrTable table) : table_(std::move(table)) {}

    const LrTable& table() const {
        return table_;
    }

    const Sppf& forest() const {
        return sppf_;
    }

    const std::vector<GssNode>& gss_nodes() const {
        return nodes_;
    }

    const std::vector<GssEdge>& gss_edges() const {
        return edges_;
    }

    ParseResult parse(const std::vector<Token>& input);

private:
    using NodeKey = std::tuple<int, int>;
    using EdgeKey = std::tuple<int, int, int, int>;

    struct NodeKeyHash {
        std::size_t operator()(const NodeKey& key) const {
            std::size_t seed = std::hash<int>{}(std::get<0>(key));
            seed ^= std::hash<int>{}(std::get<1>(key)) + 0x9e3779b9 +
                    (seed << 6) + (seed >> 2);
            return seed;
        }
    };

    struct EdgeKeyHash {
        std::size_t operator()(const EdgeKey& key) const {
            std::size_t seed = std::hash<int>{}(std::get<0>(key));
            seed ^= std::hash<int>{}(std::get<1>(key)) + 0x9e3779b9 +
                    (seed << 6) + (seed >> 2);
            seed ^= std::hash<int>{}(std::get<2>(key)) + 0x9e3779b9 +
                    (seed << 6) + (seed >> 2);
            seed ^= std::hash<int>{}(std::get<3>(key)) + 0x9e3779b9 +
                    (seed << 6) + (seed >> 2);
            return seed;
        }
    };

    void reset(int input_size);
    int intern_node(int state, int level);
    int intern_edge(int from, int to, int symbol, int sppf_node);
    void enqueue(int node_id, std::vector<int>& worklist);
    void run_reductions(int level, int lookahead);
    void process_reductions(int node_id, int level, int lookahead,
                            std::vector<int>& worklist);

    template <typename Callback>
    void enumerate_paths(int start_node, int depth, std::vector<int> prefix,
                         Callback&& callback) {
        if (depth == 0) {
            callback(start_node, prefix);
            return;
        }
        const GssNode& node = nodes_[static_cast<size_t>(start_node)];
        for (int edge_id : node.outgoing) {
            const GssEdge& edge = edges_[static_cast<size_t>(edge_id)];
            prefix.push_back(edge_id);
            enumerate_paths(edge.to, depth - 1, prefix, callback);
            prefix.pop_back();
        }
    }

    void emit_reduction(int level, int rule, const Production& production,
                        const std::vector<int>& path_edges, int path_base,
                        std::vector<int>& worklist);
    void shift_all(int position, const Token& token);
    int find_accept_root(int accept_node);
    ParseResult finish(bool accepted, int root);

    LrTable table_;
    Sppf sppf_;
    std::vector<GssNode> nodes_;
    std::vector<GssEdge> edges_;
    std::unordered_map<NodeKey, int, NodeKeyHash> node_index_;
    std::unordered_map<EdgeKey, int, EdgeKeyHash> edge_index_;
    std::vector<std::vector<int>> level_nodes_;
    std::unordered_set<int> queued_;
    int reduction_steps_ = 0;
};

#include "glr_runtime.inl"

}  // namespace glr
