#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "grammar.hpp"
#include "sppf.hpp"

namespace glr {

struct ParseTree {
    int symbol = -1;
    int rule = -1;
    int left = 0;
    int right = 0;
    SppfKind kind = SppfKind::Nonterminal;
    std::string lexeme;
    std::vector<ParseTree> children;
};

class SppfEnumerator {
public:
    explicit SppfEnumerator(const Sppf& forest) : forest_(forest) {}

    std::uint64_t count_derivations(int root) {
        count_memo_.clear();
        visiting_.clear();
        return count_node(root);
    }

    std::uint64_t count_derivations_with_priority(int root,
                                                  const Grammar& grammar) {
        priority_memo_.clear();
        return count_node_priority(root, grammar, 0);
    }

    std::vector<ParseTree> enumerate_all(int root) {
        std::vector<ParseTree> trees;
        visiting_.clear();
        enumerate_node(root, trees);
        return trees;
    }

    std::vector<ParseTree> enumerate_with_priority(int root,
                                                    const Grammar& grammar) {
        std::vector<ParseTree> trees;
        enumerate_node_priority(root, grammar, 0, trees);
        return trees;
    }

private:
    std::uint64_t count_node(int node_id) {
        const SppfNode& node = forest_.node(node_id);
        if (node.kind == SppfKind::Terminal ||
            node.kind == SppfKind::Epsilon) {
            return 1;
        }
        if (visiting_.find(node_id) != visiting_.end()) {
            throw std::runtime_error(
                "cyclic SPPF node cannot yield finitely many derivations");
        }
        auto cached = count_memo_.find(node_id);
        if (cached != count_memo_.end()) {
            return cached->second;
        }

        visiting_.insert(node_id);
        std::uint64_t total = 0;
        for (const PackedNode& pack : node.packs) {
            std::uint64_t combinations = 1;
            for (int child : pack.children) {
                combinations *= count_node(child);
            }
            total += combinations;
        }
        visiting_.erase(node_id);
        count_memo_.emplace(node_id, total);
        return total;
    }

    std::vector<int> best_rules(int node_id, const Grammar& grammar) {
        const SppfNode& node = forest_.node(node_id);
        std::vector<int> result;
        int best = 0;
        for (const PackedNode& pack : node.packs) {
            int current = grammar.production(pack.rule).priority;
            if (result.empty() || current > best) {
                best = current;
                result.clear();
                result.push_back(pack.rule);
            } else if (current == best) {
                result.push_back(pack.rule);
            }
        }
        return result;
    }

    std::uint64_t count_node_priority(int node_id, const Grammar& grammar,
                                      int depth) {
        if (depth > 100000) {
            throw std::runtime_error(
                "cyclic SPPF cannot be disambiguated by finite priorities");
        }
        const SppfNode& node = forest_.node(node_id);
        if (node.kind == SppfKind::Terminal ||
            node.kind == SppfKind::Epsilon) {
            return 1;
        }
        auto cached = priority_memo_.find(node_id);
        if (cached != priority_memo_.end()) {
            return cached->second;
        }

        int best = 0;
        bool first = true;
        for (const PackedNode& pack : node.packs) {
            int current = grammar.production(pack.rule).priority;
            if (first || current > best) {
                best = current;
                first = false;
            }
        }

        std::uint64_t total = 0;
        for (const PackedNode& pack : node.packs) {
            if (grammar.production(pack.rule).priority != best) {
                continue;
            }
            std::uint64_t combinations = 1;
            for (int child : pack.children) {
                const SppfNode& child_node = forest_.node(child);
                if (child_node.kind == SppfKind::Nonterminal) {
                    combinations *=
                        count_node_priority(child, grammar, depth + 1);
                } else {
                    combinations *= 1;
                }
            }
            total += combinations;
        }
        priority_memo_.emplace(node_id, total);
        return total;
    }

    void enumerate_node(int node_id, std::vector<ParseTree>& output) {
        const SppfNode& node = forest_.node(node_id);
        if (node.kind == SppfKind::Terminal ||
            node.kind == SppfKind::Epsilon) {
            output.push_back(ParseTree{node.symbol, -1, node.left, node.right,
                                       node.kind, "", {}});
            return;
        }
        if (visiting_.find(node_id) != visiting_.end()) {
            throw std::runtime_error(
                "cyclic SPPF node cannot yield finitely many derivations");
        }
        visiting_.insert(node_id);

        for (const PackedNode& pack : node.packs) {
            std::vector<std::vector<ParseTree>> child_alternatives;
            child_alternatives.reserve(pack.children.size());
            for (int child : pack.children) {
                std::vector<ParseTree> alternatives;
                enumerate_node(child, alternatives);
                child_alternatives.push_back(std::move(alternatives));
            }

            expand_cartesian(node, pack, child_alternatives, 0, {}, output);
        }
        visiting_.erase(node_id);
    }

    void expand_cartesian(
        const SppfNode& node, const PackedNode& pack,
        const std::vector<std::vector<ParseTree>>& child_alternatives,
        size_t index, ParseTree prefix, std::vector<ParseTree>& output) {
        if (index == child_alternatives.size()) {
            ParseTree tree;
            tree.symbol = node.symbol;
            tree.rule = pack.rule;
            tree.left = node.left;
            tree.right = node.right;
            tree.kind = SppfKind::Nonterminal;
            tree.children = std::move(prefix.children);
            output.push_back(std::move(tree));
            return;
        }
        for (const ParseTree& alternative : child_alternatives[index]) {
            ParseTree next = prefix;
            next.children.push_back(alternative);
            expand_cartesian(node, pack, child_alternatives, index + 1,
                             std::move(next), output);
        }
    }

    void enumerate_node_priority(int node_id, const Grammar& grammar,
                                 int depth,
                                 std::vector<ParseTree>& output) {
        if (depth > 100000) {
            throw std::runtime_error(
                "cyclic SPPF cannot be disambiguated by finite priorities");
        }
        const SppfNode& node = forest_.node(node_id);
        if (node.kind == SppfKind::Terminal ||
            node.kind == SppfKind::Epsilon) {
            output.push_back(ParseTree{node.symbol, -1, node.left, node.right,
                                       node.kind, "", {}});
            return;
        }

        for (int rule : best_rules(node_id, grammar)) {
            const PackedNode* selected = nullptr;
            for (const PackedNode& pack : node.packs) {
                if (pack.rule == rule) {
                    selected = &pack;
                    break;
                }
            }
            if (selected == nullptr) {
                continue;
            }

            std::vector<std::vector<ParseTree>> child_alternatives;
            child_alternatives.reserve(selected->children.size());
            for (int child : selected->children) {
                std::vector<ParseTree> alternatives;
                enumerate_node_priority(child, grammar, depth + 1,
                                        alternatives);
                child_alternatives.push_back(std::move(alternatives));
            }

            std::vector<size_t> indices(child_alternatives.size(), 0);
            while (true) {
                ParseTree tree;
                tree.symbol = node.symbol;
                tree.rule = selected->rule;
                tree.left = node.left;
                tree.right = node.right;
                tree.kind = SppfKind::Nonterminal;
                for (size_t i = 0; i < child_alternatives.size(); ++i) {
                    tree.children.push_back(
                        child_alternatives[i][indices[i]]);
                }
                output.push_back(std::move(tree));

                size_t carry = child_alternatives.size();
                while (carry > 0) {
                    --carry;
                    ++indices[carry];
                    if (indices[carry] <
                        child_alternatives[carry].size()) {
                        break;
                    }
                    if (carry == 0) {
                        return;
                    }
                    indices[carry] = 0;
                }
            }
        }
    }

    const Sppf& forest_;
    std::unordered_map<int, std::uint64_t> count_memo_;
    std::unordered_map<int, std::uint64_t> priority_memo_;
    std::unordered_set<int> visiting_;
};

}  // namespace glr
