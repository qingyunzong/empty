#pragma once

#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace glr {

inline constexpr int EPSILON = -1;

struct Production {
    int lhs = -1;
    std::vector<int> rhs;
    int priority = 0;
};

class Grammar {
public:
    int add_terminal(const std::string& name) {
        return add_symbol(name, true);
    }

    int add_nonterminal(const std::string& name) {
        return add_symbol(name, false);
    }

    int add_symbol(const std::string& name, bool terminal) {
        auto found = ids_.find(name);
        if (found != ids_.end()) {
            if (terminal_.at(static_cast<size_t>(found->second)) != terminal) {
                throw std::runtime_error("symbol '" + name +
                                         "' redeclared with a different kind");
            }
            return found->second;
        }
        int id = static_cast<int>(names_.size());
        names_.push_back(name);
        terminal_.push_back(terminal);
        ids_.emplace(name, id);
        return id;
    }

    int add_rule(int lhs, std::vector<int> rhs) {
        if (lhs < 0 || lhs >= symbol_count() || terminal_.at(static_cast<size_t>(lhs))) {
            throw std::runtime_error("production lhs must be a declared nonterminal");
        }
        for (size_t i = 0; i < rhs.size(); ++i) {
            int symbol = rhs[i];
            if (symbol == EPSILON) {
                if (rhs.size() != 1) {
                    throw std::runtime_error("epsilon may only appear as a standalone rhs");
                }
                rhs.clear();
                break;
            }
            if (symbol < 0 || symbol >= symbol_count()) {
                throw std::runtime_error("production references an undeclared symbol");
            }
        }
        Production production;
        production.lhs = lhs;
        production.rhs = std::move(rhs);
        productions_.push_back(std::move(production));
        return static_cast<int>(productions_.size()) - 1;
    }

    void set_rule_priority(int rule, int priority) {
        productions_.at(static_cast<size_t>(rule)).priority = priority;
    }

    int symbol_id(const std::string& name) const {
        auto found = ids_.find(name);
        return found == ids_.end() ? -1 : found->second;
    }

    const std::string& symbol_name(int id) const {
        return names_.at(static_cast<size_t>(id));
    }

    bool is_terminal(int id) const {
        return terminal_.at(static_cast<size_t>(id));
    }

    int symbol_count() const {
        return static_cast<int>(names_.size());
    }

    int rule_count() const {
        return static_cast<int>(productions_.size());
    }

    const Production& production(int rule) const {
        return productions_.at(static_cast<size_t>(rule));
    }

    const std::vector<Production>& productions() const {
        return productions_;
    }

private:
    std::vector<std::string> names_;
    std::vector<bool> terminal_;
    std::unordered_map<std::string, int> ids_;
    std::vector<Production> productions_;
};

}  // namespace glr
