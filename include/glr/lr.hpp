#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "first_follow.hpp"
#include "grammar.hpp"

namespace glr {

struct LrItem {
    int rule = 0;
    int dot = 0;

    bool operator==(const LrItem& other) const {
        return rule == other.rule && dot == other.dot;
    }
};

struct LrItemHash {
    std::size_t operator()(const LrItem& item) const {
        std::size_t seed = std::hash<int>{}(item.rule);
        seed ^= std::hash<int>{}(item.dot) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
        return seed;
    }
};

using LrItemSet = std::unordered_set<LrItem, LrItemHash>;

struct LrState {
    LrItemSet items;
    std::unordered_map<int, int> gotos;
};

struct LrAutomaton {
    Grammar grammar;
    int augmented_start = -1;
    int augmented_rule = -1;
    int end_terminal = -1;
    int original_start = -1;
    std::vector<LrState> states;
};

enum class ActionType {
    Shift,
    Reduce,
    Accept
};

struct LrAction {
    ActionType type = ActionType::Shift;
    int value = 0;

    bool operator==(const LrAction& other) const {
        return type == other.type && value == other.value;
    }
};

struct LrActionHash {
    std::size_t operator()(const LrAction& action) const {
        std::size_t seed = std::hash<int>{}(static_cast<int>(action.type));
        seed ^= std::hash<int>{}(action.value) + 0x9e3779b9 +
                (seed << 6) + (seed >> 2);
        return seed;
    }
};

using ActionCell = std::vector<LrAction>;

struct LrTable {
    LrAutomaton automaton;
    std::vector<std::unordered_map<int, ActionCell>> action;
    std::vector<std::unordered_map<int, int>> go_to;
    int shift_reduce_conflicts = 0;
    int reduce_reduce_conflicts = 0;
};

enum class TableKind {
    Lr0,
    Slr1
};

namespace detail {

inline LrAutomaton build_lr0_automaton(const Grammar& source, int start_symbol) {
    LrAutomaton automaton;
    automaton.grammar = source;
    automaton.original_start = start_symbol;
    automaton.augmented_start =
        automaton.grammar.add_nonterminal("__augmented_start__");
    automaton.end_terminal =
        automaton.grammar.add_terminal("__end__");
    automaton.augmented_rule =
        automaton.grammar.add_rule(automaton.augmented_start, {start_symbol});

    const Grammar& grammar = automaton.grammar;

    auto closure = [&](LrItemSet items) {
        std::vector<LrItem> worklist(items.begin(), items.end());
        for (size_t cursor = 0; cursor < worklist.size(); ++cursor) {
            const LrItem& item = worklist[cursor];
            const Production& production = grammar.production(item.rule);
            if (item.dot >= static_cast<int>(production.rhs.size())) {
                continue;
            }
            int symbol = production.rhs[static_cast<size_t>(item.dot)];
            if (grammar.is_terminal(symbol)) {
                continue;
            }
            for (int rule = 0; rule < grammar.rule_count(); ++rule) {
                if (grammar.production(rule).lhs == symbol &&
                    items.insert(LrItem{rule, 0}).second) {
                    worklist.push_back(LrItem{rule, 0});
                }
            }
        }
        return items;
    };

    auto goto_set = [&](const LrItemSet& items, int symbol) {
        LrItemSet moved;
        for (const LrItem& item : items) {
            const Production& production = grammar.production(item.rule);
            if (item.dot < static_cast<int>(production.rhs.size()) &&
                production.rhs[static_cast<size_t>(item.dot)] == symbol) {
                moved.insert(LrItem{item.rule, item.dot + 1});
            }
        }
        return moved.empty() ? moved : closure(std::move(moved));
    };

    struct ItemSetHash {
        std::size_t operator()(const LrItemSet& items) const {
            std::vector<LrItem> sorted(items.begin(), items.end());
            std::sort(sorted.begin(), sorted.end(),
                      [](const LrItem& left, const LrItem& right) {
                          return left.rule == right.rule ? left.dot < right.dot
                                                         : left.rule < right.rule;
                      });
            std::size_t seed = 0;
            LrItemHash hasher;
            for (const LrItem& item : sorted) {
                seed ^= hasher(item) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            }
            return seed;
        }
    };

    std::unordered_map<LrItemSet, int, ItemSetHash> state_ids;
    LrItemSet initial =
        closure(LrItemSet{LrItem{automaton.augmented_rule, 0}});
    automaton.states.push_back(LrState{initial, {}});
    state_ids.emplace(std::move(initial), 0);

    for (size_t queue = 0; queue < automaton.states.size(); ++queue) {
        LrItemSet items = automaton.states[queue].items;
        for (int symbol = 0; symbol < grammar.symbol_count(); ++symbol) {
            LrItemSet next = goto_set(items, symbol);
            if (next.empty()) {
                continue;
            }
            auto found = state_ids.find(next);
            int target;
            if (found == state_ids.end()) {
                target = static_cast<int>(automaton.states.size());
                automaton.states.push_back(LrState{next, {}});
                state_ids.emplace(std::move(next), target);
            } else {
                target = found->second;
            }
            automaton.states[queue].gotos[symbol] = target;
        }
    }

    return automaton;
}

inline void add_action(ActionCell& cell, LrAction action) {
    if (std::find(cell.begin(), cell.end(), action) == cell.end()) {
        cell.push_back(action);
    }
}

}  // namespace detail

inline LrTable build_lr_table(const Grammar& grammar, int start_symbol,
                              TableKind kind) {
    LrTable table;
    table.automaton = detail::build_lr0_automaton(grammar, start_symbol);
    const LrAutomaton& automaton = table.automaton;
    const Grammar& augmented = automaton.grammar;
    FirstFollow first_follow(augmented, start_symbol,
                             automaton.end_terminal);

    int state_count = static_cast<int>(automaton.states.size());
    table.action.resize(static_cast<size_t>(state_count));
    table.go_to.resize(static_cast<size_t>(state_count));

    for (int state_id = 0; state_id < state_count; ++state_id) {
        const LrState& state = automaton.states[static_cast<size_t>(state_id)];
        for (const auto& transition : state.gotos) {
            int symbol = transition.first;
            int target = transition.second;
            if (augmented.is_terminal(symbol)) {
                detail::add_action(table.action[static_cast<size_t>(state_id)][symbol],
                                   LrAction{ActionType::Shift, target});
            } else {
                table.go_to[static_cast<size_t>(state_id)][symbol] = target;
            }
        }

        for (const LrItem& item : state.items) {
            const Production& production = augmented.production(item.rule);
            if (item.dot != static_cast<int>(production.rhs.size())) {
                continue;
            }
            if (item.rule == automaton.augmented_rule) {
                detail::add_action(
                    table.action[static_cast<size_t>(state_id)]
                                [automaton.end_terminal],
                    LrAction{ActionType::Accept, 0});
                continue;
            }

            std::vector<int> lookaheads;
            if (kind == TableKind::Lr0) {
                for (int symbol = 0; symbol < augmented.symbol_count(); ++symbol) {
                    if (augmented.is_terminal(symbol)) {
                        lookaheads.push_back(symbol);
                    }
                }
            } else {
                const SymbolSet& follow = first_follow.follow(production.lhs);
                for (int symbol = 0; symbol < augmented.symbol_count(); ++symbol) {
                    if (augmented.is_terminal(symbol) &&
                        follow.test(static_cast<size_t>(symbol))) {
                        lookaheads.push_back(symbol);
                    }
                }
            }

            for (int terminal : lookaheads) {
                detail::add_action(
                    table.action[static_cast<size_t>(state_id)][terminal],
                    LrAction{ActionType::Reduce, item.rule});
            }
        }
    }

    for (const auto& row : table.action) {
        for (const auto& entry : row) {
            const ActionCell& cell = entry.second;
            int shifts = 0;
            int reduces = 0;
            for (const LrAction& action : cell) {
                if (action.type == ActionType::Shift) {
                    ++shifts;
                } else if (action.type == ActionType::Reduce) {
                    ++reduces;
                }
            }
            if (shifts > 0 && reduces > 0) {
                ++table.shift_reduce_conflicts;
            }
            if (reduces > 1) {
                ++table.reduce_reduce_conflicts;
            }
        }
    }

    return table;
}

}  // namespace glr
