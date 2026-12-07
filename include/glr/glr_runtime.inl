#pragma once

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <unordered_set>
#include <vector>

inline void GlrParser::reset(int input_size) {
    nodes_.clear();
    edges_.clear();
    sppf_ = Sppf();
    node_index_.clear();
    edge_index_.clear();
    level_nodes_.clear();
    level_nodes_.resize(static_cast<size_t>(input_size) + 1);
    queued_.clear();
    reduction_steps_ = 0;
}

inline int GlrParser::intern_node(int state, int level) {
    NodeKey key{state, level};
    auto found = node_index_.find(key);
    if (found != node_index_.end()) {
        return found->second;
    }
    int id = static_cast<int>(nodes_.size());
    nodes_.push_back(GssNode{state, level, {}});
    node_index_.emplace(std::move(key), id);
    return id;
}

inline int GlrParser::intern_edge(int from, int to, int symbol,
                                  int sppf_node) {
    EdgeKey key{from, to, symbol, sppf_node};
    auto found = edge_index_.find(key);
    if (found != edge_index_.end()) {
        return found->second;
    }
    int id = static_cast<int>(edges_.size());
    edges_.push_back(GssEdge{from, to, symbol, sppf_node});
    nodes_[static_cast<size_t>(from)].outgoing.push_back(id);
    edge_index_.emplace(std::move(key), id);
    return id;
}

inline void GlrParser::enqueue(int node_id, std::vector<int>& worklist) {
    if (queued_.insert(node_id).second) {
        worklist.push_back(node_id);
    }
}

inline void GlrParser::run_reductions(int level, int lookahead) {
    std::vector<int> worklist;
    queued_.clear();
    for (int node_id : level_nodes_[static_cast<size_t>(level)]) {
        enqueue(node_id, worklist);
    }

    constexpr int safety_cap = 2'000'000;
    for (size_t cursor = 0; cursor < worklist.size(); ++cursor) {
        if (reduction_steps_ > safety_cap) {
            throw std::runtime_error(
                "GLR reduction did not converge (epsilon cycle guard)");
        }
        int node_id = worklist[cursor];
        queued_.erase(node_id);
        process_reductions(node_id, level, lookahead, worklist);
    }
}

inline void GlrParser::process_reductions(int node_id, int level,
                                          int lookahead,
                                          std::vector<int>& worklist) {
    const GssNode& node = nodes_[static_cast<size_t>(node_id)];
    const auto& action_map = table_.action[static_cast<size_t>(node.state)];

    std::unordered_set<int> rules;
    auto cell = action_map.find(lookahead);
    if (cell != action_map.end()) {
        for (const LrAction& action : cell->second) {
            if (action.type == ActionType::Reduce) {
                rules.insert(action.value);
            }
        }
    }

    for (int rule : rules) {
        const Production& production =
            table_.automaton.grammar.production(rule);
        enumerate_paths(
            node_id, static_cast<int>(production.rhs.size()),
            std::vector<int>{},
            [&](int path_base, const std::vector<int>& path_edges) {
                emit_reduction(level, rule, production, path_edges,
                               path_base, worklist);
            });
    }
}

inline void GlrParser::emit_reduction(
    int level, int rule, const Production& production,
    const std::vector<int>& path_edges, int path_base,
    std::vector<int>& worklist) {
    std::vector<int> reversed = path_edges;
    std::reverse(reversed.begin(), reversed.end());

    std::vector<int> children;
    children.reserve(reversed.size());
    for (int edge_id : reversed) {
        children.push_back(edges_[static_cast<size_t>(edge_id)].sppf_node);
    }

    int left = level;
    int right = level;
    if (!reversed.empty()) {
        const SppfNode& first =
            sppf_.node(edges_[static_cast<size_t>(reversed.front())].sppf_node);
        const SppfNode& last =
            sppf_.node(edges_[static_cast<size_t>(reversed.back())].sppf_node);
        left = first.left;
        right = last.right;
    }

    int forest_node =
        sppf_.intern_nonterminal(production.lhs, left, right);
    sppf_.add_pack(forest_node, rule, children);

    int base_node = path_base;

    int base_state = nodes_[static_cast<size_t>(base_node)].state;
    auto transition =
        table_.go_to[static_cast<size_t>(base_state)].find(production.lhs);
    if (transition == table_.go_to[static_cast<size_t>(base_state)].end()) {
        return;
    }

    int target = intern_node(transition->second, level);
    auto level_position =
        std::find(level_nodes_[static_cast<size_t>(level)].begin(),
                  level_nodes_[static_cast<size_t>(level)].end(), target);
    bool node_existed =
        level_position != level_nodes_[static_cast<size_t>(level)].end();
    if (!node_existed) {
        level_nodes_[static_cast<size_t>(level)].push_back(target);
    }

    bool edge_existed =
        edge_index_.find(
            EdgeKey{target, base_node, production.lhs, forest_node}) !=
        edge_index_.end();
    intern_edge(target, base_node, production.lhs, forest_node);
    ++reduction_steps_;

    if (!node_existed || !edge_existed) {
        enqueue(target, worklist);
    }
}

inline void GlrParser::shift_all(int position, const Token& token) {
    int terminal = token.terminal;
    int terminal_node = sppf_.intern_terminal(terminal, position);

    for (int node_id : level_nodes_[static_cast<size_t>(position)]) {
        const GssNode& node = nodes_[static_cast<size_t>(node_id)];
        auto found =
            table_.action[static_cast<size_t>(node.state)].find(terminal);
        if (found == table_.action[static_cast<size_t>(node.state)].end()) {
            continue;
        }
        for (const LrAction& action : found->second) {
            if (action.type != ActionType::Shift) {
                continue;
            }
            int target = intern_node(action.value, position + 1);
            auto& next_level = level_nodes_[static_cast<size_t>(position + 1)];
            if (std::find(next_level.begin(), next_level.end(), target) ==
                next_level.end()) {
                next_level.push_back(target);
            }
            intern_edge(target, node_id, terminal, terminal_node);
        }
    }
}

inline int GlrParser::find_accept_root(int accept_node) {
    const GssNode& node = nodes_[static_cast<size_t>(accept_node)];
    int original_start = table_.automaton.original_start;
    for (int edge_id : node.outgoing) {
        const GssEdge& edge = edges_[static_cast<size_t>(edge_id)];
        if (edge.symbol != original_start) {
            continue;
        }
        return edge.sppf_node;
    }
    return -1;
}

inline ParseResult GlrParser::finish(bool accepted, int root) {
    ParseResult result;
    result.accepted = accepted;
    result.root = root;
    result.stats.gss_nodes = static_cast<int>(nodes_.size());
    result.stats.gss_edges = static_cast<int>(edges_.size());
    result.stats.sppf_nodes = sppf_.node_count();
    result.stats.packed_nodes = sppf_.packed_node_count();
    result.stats.reduction_steps = reduction_steps_;
    return result;
}

inline ParseResult GlrParser::parse(const std::vector<Token>& input) {
    reset(static_cast<int>(input.size()));
    const Grammar& grammar = table_.automaton.grammar;

    for (const Token& token : input) {
        if (token.terminal < 0 ||
            token.terminal >= grammar.symbol_count() ||
            !grammar.is_terminal(token.terminal)) {
            throw std::runtime_error(
                "input contains an undeclared terminal");
        }
    }

    int initial_node = intern_node(0, 0);
    level_nodes_[0].push_back(initial_node);

    for (int position = 0; position <= static_cast<int>(input.size());
         ++position) {
        int lookahead = position < static_cast<int>(input.size())
                            ? input[static_cast<size_t>(position)].terminal
                            : table_.automaton.end_terminal;
        run_reductions(position, lookahead);

        if (position == static_cast<int>(input.size())) {
            break;
        }
        shift_all(position, input[static_cast<size_t>(position)]);
        if (level_nodes_[static_cast<size_t>(position + 1)].empty()) {
            return finish(false, -1);
        }
    }

    int end_terminal = table_.automaton.end_terminal;
    for (int node_id : level_nodes_.back()) {
        const GssNode& node = nodes_[static_cast<size_t>(node_id)];
        auto row =
            table_.action[static_cast<size_t>(node.state)].find(end_terminal);
        if (row == table_.action[static_cast<size_t>(node.state)].end()) {
            continue;
        }
        for (const LrAction& action : row->second) {
            if (action.type == ActionType::Accept) {
                return finish(true, find_accept_root(node_id));
            }
        }
    }
    return finish(false, -1);
}
