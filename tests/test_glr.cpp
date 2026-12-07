#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "glr/glr_all.hpp"
#include "test_framework.hpp"

using namespace glr;

namespace {

std::uint64_t catalan(int n) {
    std::uint64_t result = 1;
    for (int k = 1; k <= n; ++k) {
        result = result * 2 * static_cast<std::uint64_t>(2 * k - 1) /
                 static_cast<std::uint64_t>(k + 1);
    }
    return result;
}

struct ArithmeticGrammar {
    Grammar grammar;
    int expr = grammar.add_nonterminal("E");
    int plus = grammar.add_terminal("+");
    int star = grammar.add_terminal("*");
    int open = grammar.add_terminal("(");
    int close = grammar.add_terminal(")");
    int number = grammar.add_terminal("n");

    ArithmeticGrammar() {
        grammar.add_rule(expr, {expr, plus, expr});
        grammar.add_rule(expr, {expr, star, expr});
        grammar.add_rule(expr, {open, expr, close});
        grammar.add_rule(expr, {number});
    }
};

std::vector<Token> arithmetic_input(int numbers) {
    ArithmeticGrammar built;
    std::vector<Token> tokens;
    for (int i = 0; i < numbers; ++i) {
        if (i > 0) {
            tokens.emplace_back(built.plus);
        }
        tokens.emplace_back(built.number);
    }
    return tokens;
}

}  // namespace

TEST_CASE("first_follow_sets_for_nullable_grammar") {
    Grammar grammar;
    int s = grammar.add_nonterminal("S");
    int a = grammar.add_nonterminal("A");
    int b = grammar.add_nonterminal("B");
    int x = grammar.add_terminal("x");
    int y = grammar.add_terminal("y");
    int z = grammar.add_terminal("z");
    grammar.add_rule(s, {a, b});
    grammar.add_rule(a, {x});
    grammar.add_rule(a, {EPSILON});
    grammar.add_rule(b, {y});
    grammar.add_rule(b, {z});

    FirstFollow sets(grammar);
    CHECK(sets.first_terminals(a) == std::set<int>({x}));
    CHECK(sets.nullable(a));
    CHECK(!sets.nullable(b));
    CHECK(sets.first_terminals(s) == std::set<int>({x, y, z}));
    CHECK(sets.follow_terminals(a) == std::set<int>({y, z}));
}

TEST_CASE("slr_table_preserves_shift_reduce_conflicts") {
    ArithmeticGrammar built;
    LrTable table =
        build_lr_table(built.grammar, built.expr, TableKind::Slr1);
    CHECK(table.shift_reduce_conflicts >= 2);
    CHECK_EQ(table.reduce_reduce_conflicts, 0);

    bool conflict_cell_found = false;
    for (const auto& row : table.action) {
        for (const auto& cell : row) {
            bool shift = false;
            bool reduce = false;
            for (const LrAction& action : cell.second) {
                shift |= action.type == ActionType::Shift;
                reduce |= action.type == ActionType::Reduce;
            }
            conflict_cell_found |= shift && reduce;
        }
    }
    CHECK(conflict_cell_found);
}

TEST_CASE("ambiguous_arithmetic_catalan_derivations") {
    ArithmeticGrammar built;
    GlrParser parser(built.grammar, built.expr);

    for (int operands = 1; operands <= 9; ++operands) {
        ParseResult result = parser.parse(arithmetic_input(operands));
        CHECK(result.accepted);
        CHECK(result.root >= 0);
        SppfEnumerator enumerator(parser.forest());
        std::uint64_t counted = enumerator.count_derivations(result.root);
        std::uint64_t expected = catalan(operands - 1);
        CHECK_EQ(counted, expected);

        std::vector<ParseTree> trees = enumerator.enumerate_all(result.root);
        CHECK_EQ(static_cast<std::uint64_t>(trees.size()), expected);
    }
}

TEST_CASE("enumerated_trees_have_no_duplicates") {
    ArithmeticGrammar built;
    GlrParser parser(built.grammar, built.expr);
    ParseResult result = parser.parse(arithmetic_input(5));
    CHECK(result.accepted);

    SppfEnumerator enumerator(parser.forest());
    std::vector<ParseTree> trees = enumerator.enumerate_all(result.root);
    CHECK_EQ(trees.size(), catalan(4));

    std::function<std::string(const ParseTree&)> signature =
        [&](const ParseTree& tree) {
            std::string key =
                std::to_string(tree.symbol) + "r" +
                std::to_string(tree.rule) + "(" +
                std::to_string(tree.left) + "," +
                std::to_string(tree.right) + ")";
            for (const ParseTree& child : tree.children) {
                key += "{" + signature(child) + "}";
            }
            return key;
        };

    std::set<std::string> seen;
    for (const ParseTree& tree : trees) {
        CHECK(seen.insert(signature(tree)).second);
    }
}

TEST_CASE("dangling_else_two_derivations_and_priority_resolution") {
    Grammar grammar;
    int stmt = grammar.add_nonterminal("stmt");
    int if_kw = grammar.add_terminal("if");
    int expr = grammar.add_terminal("expr");
    int then_kw = grammar.add_terminal("then");
    int else_kw = grammar.add_terminal("else");
    int other = grammar.add_terminal("other");

    int matched_rule =
        grammar.add_rule(stmt, {if_kw, expr, then_kw, stmt, else_kw, stmt});
    grammar.add_rule(stmt, {if_kw, expr, then_kw, stmt});
    grammar.add_rule(stmt, {other});

    LrTable table = build_lr_table(grammar, stmt, TableKind::Slr1);
    CHECK(table.shift_reduce_conflicts >= 1);

    GlrParser parser(grammar, stmt);
    std::vector<Token> input = {
        Token(if_kw), Token(expr), Token(then_kw),
        Token(if_kw), Token(expr), Token(then_kw), Token(other),
        Token(else_kw), Token(other)};
    ParseResult result = parser.parse(input);
    CHECK(result.accepted);

    SppfEnumerator enumerator(parser.forest());
    CHECK_EQ(enumerator.count_derivations(result.root),
             static_cast<std::uint64_t>(2));

    grammar.set_rule_priority(matched_rule, 10);
    GlrParser priority_parser(grammar, stmt);
    ParseResult priority_result = priority_parser.parse(input);
    CHECK(priority_result.accepted);
    SppfEnumerator priority_enumerator(priority_parser.forest());
    CHECK_EQ(priority_enumerator.count_derivations_with_priority(
                 priority_result.root, grammar),
             static_cast<std::uint64_t>(1));
    std::vector<ParseTree> resolved =
        priority_enumerator.enumerate_with_priority(priority_result.root,
                                                    grammar);
    CHECK_EQ(resolved.size(), static_cast<size_t>(1));

    const ParseTree& outer = resolved.front();
    CHECK_EQ(outer.children.size(), static_cast<size_t>(6));
    CHECK_EQ(outer.rule, matched_rule);
    const ParseTree& inner_if = outer.children[3];
    CHECK_EQ(inner_if.symbol, stmt);
    const ParseTree& trailing = outer.children[5];
    CHECK_EQ(trailing.symbol, stmt);
}

TEST_CASE("left_recursion_and_right_recursion") {
    Grammar grammar;
    int list = grammar.add_nonterminal("L");
    int item = grammar.add_terminal("a");
    int sep = grammar.add_terminal(",");

    grammar.add_rule(list, {list, sep, item});
    grammar.add_rule(list, {item});

    GlrParser left_parser(grammar, list);
    std::vector<Token> input = {Token(item), Token(sep), Token(item),
                                Token(sep), Token(item)};
    ParseResult left_result = left_parser.parse(input);
    CHECK(left_result.accepted);
    SppfEnumerator left_enumerator(left_parser.forest());
    CHECK_EQ(left_enumerator.count_derivations(left_result.root),
             static_cast<std::uint64_t>(1));

    Grammar right_grammar;
    int right_list = right_grammar.add_nonterminal("R");
    int right_item = right_grammar.add_terminal("a");
    int right_sep = right_grammar.add_terminal(",");
    right_grammar.add_rule(right_list,
                           {right_item, right_sep, right_list});
    right_grammar.add_rule(right_list, {right_item});

    GlrParser right_parser(right_grammar, right_list);
    std::vector<Token> right_input = {
        Token(right_item), Token(right_sep), Token(right_item),
        Token(right_sep), Token(right_item)};
    ParseResult right_result = right_parser.parse(right_input);
    CHECK(right_result.accepted);
    SppfEnumerator right_enumerator(right_parser.forest());
    CHECK_EQ(right_enumerator.count_derivations(right_result.root),
             static_cast<std::uint64_t>(1));
}

TEST_CASE("epsilon_reduce_reduce_conflict_grammar") {
    Grammar grammar;
    int s = grammar.add_nonterminal("S");
    int a = grammar.add_nonterminal("A");
    int b = grammar.add_nonterminal("B");
    int x = grammar.add_terminal("x");
    grammar.add_rule(s, {a});
    grammar.add_rule(s, {b});
    grammar.add_rule(a, {EPSILON});
    grammar.add_rule(b, {EPSILON});
    grammar.add_rule(a, {x});

    LrTable table = build_lr_table(grammar, s, TableKind::Slr1);
    CHECK(table.reduce_reduce_conflicts >= 1);

    GlrParser parser(grammar, s);
    ParseResult with_x = parser.parse({Token(x)});
    CHECK(with_x.accepted);
    SppfEnumerator with_x_enum(parser.forest());
    CHECK_EQ(with_x_enum.count_derivations(with_x.root),
             static_cast<std::uint64_t>(1));

    ParseResult empty = parser.parse({});
    CHECK(empty.accepted);
    SppfEnumerator empty_enum(parser.forest());
    CHECK_EQ(empty_enum.count_derivations(empty.root),
             static_cast<std::uint64_t>(2));
}

TEST_CASE("nullable_left_recursive_grammar_terminates") {
    Grammar grammar;
    int s = grammar.add_nonterminal("S");
    int a = grammar.add_terminal("a");
    grammar.add_rule(s, {s, a});
    grammar.add_rule(s, {EPSILON});

    GlrParser parser(grammar, s);
    ParseResult empty = parser.parse({});
    CHECK(empty.accepted);
    ParseResult three = parser.parse({Token(a), Token(a), Token(a)});
    CHECK(three.accepted);
    CHECK(three.stats.gss_nodes > 0);
    CHECK(three.stats.reduction_steps > 0);

    SppfEnumerator cyclic_enumerator(parser.forest());
    bool threw = false;
    try {
        cyclic_enumerator.enumerate_all(three.root);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE("nullable_chain_has_finite_derivations") {
    Grammar grammar;
    int s = grammar.add_nonterminal("S");
    int a = grammar.add_nonterminal("A");
    int x = grammar.add_terminal("x");
    grammar.add_rule(s, {a, x});
    grammar.add_rule(a, {EPSILON});

    GlrParser parser(grammar, s);
    ParseResult result = parser.parse({Token(x)});
    CHECK(result.accepted);
    SppfEnumerator enumerator(parser.forest());
    CHECK_EQ(enumerator.count_derivations(result.root),
             static_cast<std::uint64_t>(1));
}

TEST_CASE("invalid_input_is_rejected_without_crash") {
    Grammar grammar;
    int s = grammar.add_nonterminal("S");
    int a = grammar.add_terminal("a");
    grammar.add_rule(s, {a, a});

    GlrParser parser(grammar, s);
    ParseResult result = parser.parse({Token(a)});
    CHECK(!result.accepted);
    CHECK_EQ(result.root, -1);
}

TEST_CASE("lr0_has_more_conflicts_than_slr_but_glr_accepts") {
    Grammar grammar;
    int s = grammar.add_nonterminal("S");
    int l = grammar.add_nonterminal("L");
    int r = grammar.add_nonterminal("R");
    int star = grammar.add_terminal("*");
    int id = grammar.add_terminal("id");
    int eq = grammar.add_terminal("=");

    grammar.add_rule(s, {l, eq, r});
    grammar.add_rule(s, {r});
    grammar.add_rule(l, {star, r});
    grammar.add_rule(l, {id});
    grammar.add_rule(r, {l});

    LrTable slr = build_lr_table(grammar, s, TableKind::Slr1);
    LrTable lr0 = build_lr_table(grammar, s, TableKind::Lr0);
    auto count_reduce_entries = [](const LrTable& table) {
        int total = 0;
        for (const auto& row : table.action) {
            for (const auto& cell : row) {
                for (const LrAction& action : cell.second) {
                    if (action.type == ActionType::Reduce) {
                        ++total;
                    }
                }
            }
        }
        return total;
    };
    CHECK(count_reduce_entries(lr0) > count_reduce_entries(slr));
    CHECK(lr0.shift_reduce_conflicts >= slr.shift_reduce_conflicts);

    GlrParser parser(lr0);
    ParseResult result =
        parser.parse({Token(star), Token(id), Token(eq), Token(id)});
    CHECK(result.accepted);
}

TEST_CASE("sppf_sharing_keeps_nodes_compressed") {
    ArithmeticGrammar built;
    GlrParser parser(built.grammar, built.expr);
    ParseResult result = parser.parse(arithmetic_input(6));
    CHECK(result.accepted);

    SppfEnumerator enumerator(parser.forest());
    CHECK_EQ(enumerator.count_derivations(result.root), catalan(5));
    CHECK(result.stats.sppf_nodes < result.stats.packed_nodes);
    CHECK(result.stats.gss_nodes < result.stats.gss_edges);
}

int main() {
    return glr_test::run_all();
}
