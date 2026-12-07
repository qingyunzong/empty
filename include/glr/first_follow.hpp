#pragma once

#include <bitset>
#include <set>
#include <vector>

#include "grammar.hpp"

namespace glr {

inline constexpr int FIRST_FOLLOW_MAX_SYMBOLS = 1024;

using SymbolSet = std::bitset<FIRST_FOLLOW_MAX_SYMBOLS>;

class FirstFollow {
public:
    FirstFollow(const Grammar& grammar, int follow_seed_symbol = -1,
                int follow_seed_terminal = -1)
        : grammar_(grammar),
          first_(static_cast<size_t>(grammar.symbol_count())),
          follow_(static_cast<size_t>(grammar.symbol_count())) {
        compute_first();
        if (follow_seed_symbol >= 0 && follow_seed_terminal >= 0) {
            follow_[static_cast<size_t>(follow_seed_symbol)].set(
                static_cast<size_t>(follow_seed_terminal));
        }
        compute_follow();
    }

    const SymbolSet& first(int symbol) const {
        return first_.at(static_cast<size_t>(symbol));
    }

    const SymbolSet& follow(int symbol) const {
        return follow_.at(static_cast<size_t>(symbol));
    }

    bool nullable(int symbol) const {
        return first(symbol).test(static_cast<size_t>(EPSILON_OFFSET));
    }

    std::set<int> first_terminals(int symbol) const {
        return to_terminal_set(first(symbol));
    }

    std::set<int> follow_terminals(int symbol) const {
        return to_terminal_set(follow(symbol));
    }

private:
    static constexpr int EPSILON_OFFSET = FIRST_FOLLOW_MAX_SYMBOLS - 1;

    std::set<int> to_terminal_set(const SymbolSet& set) const {
        std::set<int> result;
        for (int symbol = 0; symbol < grammar_.symbol_count(); ++symbol) {
            if (grammar_.is_terminal(symbol) &&
                set.test(static_cast<size_t>(symbol))) {
                result.insert(symbol);
            }
        }
        return result;
    }

    void compute_first() {
        for (int symbol = 0; symbol < grammar_.symbol_count(); ++symbol) {
            if (grammar_.is_terminal(symbol)) {
                first_[static_cast<size_t>(symbol)].set(static_cast<size_t>(symbol));
            }
        }

        bool changed = true;
        while (changed) {
            changed = false;
            for (const Production& production : grammar_.productions()) {
                SymbolSet before = first_[static_cast<size_t>(production.lhs)];
                if (production.rhs.empty()) {
                    first_[static_cast<size_t>(production.lhs)].set(
                        static_cast<size_t>(EPSILON_OFFSET));
                } else {
                    bool all_nullable = true;
                    for (int symbol : production.rhs) {
                        SymbolSet next = first_[static_cast<size_t>(symbol)];
                        next.reset(static_cast<size_t>(EPSILON_OFFSET));
                        first_[static_cast<size_t>(production.lhs)] |= next;
                        if (!first_[static_cast<size_t>(symbol)].test(
                                static_cast<size_t>(EPSILON_OFFSET))) {
                            all_nullable = false;
                            break;
                        }
                    }
                    if (all_nullable) {
                        first_[static_cast<size_t>(production.lhs)].set(
                            static_cast<size_t>(EPSILON_OFFSET));
                    }
                }
                changed |= before != first_[static_cast<size_t>(production.lhs)];
            }
        }
    }

    void compute_follow() {
        nullable_.assign(static_cast<size_t>(grammar_.symbol_count()), false);
        for (int symbol = 0; symbol < grammar_.symbol_count(); ++symbol) {
            if (!grammar_.is_terminal(symbol)) {
                nullable_[static_cast<size_t>(symbol)] =
                    first_[static_cast<size_t>(symbol)].test(
                        static_cast<size_t>(EPSILON_OFFSET));
            }
        }

        bool changed = true;
        while (changed) {
            changed = false;
            for (const Production& production : grammar_.productions()) {
                const std::vector<int>& rhs = production.rhs;
                for (size_t i = 0; i < rhs.size(); ++i) {
                    int symbol = rhs[i];
                    if (grammar_.is_terminal(symbol)) {
                        continue;
                    }

                    SymbolSet addition;
                    bool suffix_nullable = true;
                    for (size_t j = i + 1; j < rhs.size(); ++j) {
                        SymbolSet first_set =
                            first_[static_cast<size_t>(rhs[j])];
                        first_set.reset(
                            static_cast<size_t>(EPSILON_OFFSET));
                        addition |= first_set;
                        if (!nullable_[static_cast<size_t>(rhs[j])]) {
                            suffix_nullable = false;
                            break;
                        }
                    }
                    if (suffix_nullable) {
                        addition |=
                            follow_[static_cast<size_t>(production.lhs)];
                    }

                    SymbolSet before =
                        follow_[static_cast<size_t>(symbol)];
                    follow_[static_cast<size_t>(symbol)] |= addition;
                    changed |= before != follow_[static_cast<size_t>(symbol)];
                }
            }
        }
    }

    const Grammar& grammar_;
    std::vector<SymbolSet> first_;
    std::vector<SymbolSet> follow_;
    std::vector<bool> nullable_;
};

}  // namespace glr
