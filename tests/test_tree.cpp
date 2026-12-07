#include "profmerge/folded_stack.hpp"
#include "test_framework.hpp"
#include <vector>

using profmerge::FoldedSample;
using profmerge::InlineView;
using profmerge::PhysicalFrame;

namespace {

PhysicalFrame physical(const std::string& function) {
    PhysicalFrame frame;
    frame.function = function;
    return frame;
}

PhysicalFrame physicalWithInline(const std::string& function,
                                 const std::string& inline_function) {
    PhysicalFrame frame;
    frame.function = function;
    frame.inline_frames.push_back({inline_function, "inl.cc", 11});
    return frame;
}

FoldedSample makeSample(std::vector<PhysicalFrame> frames, double weight) {
    FoldedSample sample;
    sample.frames = std::move(frames);
    sample.weight = weight;
    return sample;
}

const profmerge::ProfileTree::Node* findPath(const profmerge::ProfileTree& tree,
                                  const std::vector<std::string>& functions) {
    const profmerge::ProfileTree::Node* current = &tree.node(tree.rootId());
    for (const std::string& function : functions) {
        const profmerge::ProfileTree::Node* next = nullptr;
        for (const auto& child : current->children) {
            const profmerge::ProfileTree::Node& candidate = tree.node(child.second);
            if (candidate.function == function) {
                next = &candidate;
                break;
            }
        }
        if (next == nullptr) {
            return nullptr;
        }
        current = next;
    }
    return current;
}

}  // namespace

TEST_CASE(tree_prefix_merge_and_invariant) {
    profmerge::ProfileTree tree;
    tree.addSample(makeSample({physical("main"), physical("foo"), physical("bar")}, 3.0));
    tree.addSample(makeSample({physical("main"), physical("foo"), physical("baz")}, 5.0));
    tree.addSample(makeSample({physical("main"), physical("qux")}, 2.0));

    CHECK(tree.checkInvariants().ok);
    CHECK_NEAR(tree.totalWeight(), 10.0, 1e-15);

    const profmerge::ProfileTree::Node* main = findPath(tree, std::vector<std::string>{"main"});
    const profmerge::ProfileTree::Node* foo = findPath(tree, std::vector<std::string>{"main", "foo"});
    const profmerge::ProfileTree::Node* bar = findPath(tree, std::vector<std::string>{"main", "foo", "bar"});
    const profmerge::ProfileTree::Node* baz = findPath(tree, std::vector<std::string>{"main", "foo", "baz"});
    const profmerge::ProfileTree::Node* qux = findPath(tree, std::vector<std::string>{"main", "qux"});
    CHECK(main != nullptr && foo != nullptr && bar != nullptr &&
          baz != nullptr && qux != nullptr);

    CHECK_NEAR(main->inclusive_weight, 10.0, 1e-15);
    CHECK_NEAR(foo->inclusive_weight, 8.0, 1e-15);
    CHECK_NEAR(bar->inclusive_weight, 3.0, 1e-15);
    CHECK_NEAR(baz->inclusive_weight, 5.0, 1e-15);
    CHECK_NEAR(qux->inclusive_weight, 2.0, 1e-15);
    CHECK_NEAR(bar->self_weight, 3.0, 1e-15);
    CHECK_NEAR(foo->self_weight, 0.0, 1e-15);
    CHECK_EQ(tree.nodeCount(), 6u);
}

TEST_CASE(tree_direct_recursion_conservation) {
    profmerge::ProfileTree tree;
    tree.addSample(makeSample({physical("A"), physical("A"), physical("A")}, 2.0));
    tree.addSample(makeSample({physical("A"), physical("B")}, 4.0));

    CHECK(tree.checkInvariants().ok);
    CHECK_NEAR(tree.totalWeight(), 6.0, 1e-15);

    const profmerge::ProfileTree::Node* outer = findPath(tree, std::vector<std::string>{"A"});
    const profmerge::ProfileTree::Node* inner = findPath(tree, std::vector<std::string>{"A", "A"});
    const profmerge::ProfileTree::Node* innermost = findPath(tree, std::vector<std::string>{"A", "A", "A"});
    const profmerge::ProfileTree::Node* b = findPath(tree, std::vector<std::string>{"A", "B"});
    CHECK(outer != nullptr && inner != nullptr && innermost != nullptr &&
          b != nullptr);

    CHECK(!outer->recursive_occurrence);
    CHECK(inner->recursive_occurrence);
    CHECK(innermost->recursive_occurrence);
    CHECK_NEAR(outer->inclusive_weight, 6.0, 1e-15);
    CHECK_NEAR(inner->inclusive_weight, 2.0, 1e-15);
    CHECK_NEAR(innermost->inclusive_weight, 2.0, 1e-15);
    CHECK_NEAR(inner->recursive_weight, 2.0, 1e-15);
    CHECK_NEAR(b->inclusive_weight, 4.0, 1e-15);

    auto functions = tree.aggregateByFunction();
    auto aggregate_a = functions.find("A");
    auto aggregate_b = functions.find("B");
    CHECK(aggregate_a != functions.end() && aggregate_b != functions.end());
    // First occurrence only: no per-sample double accumulation.
    CHECK_NEAR(aggregate_a->second.inclusive_weight, 6.0, 1e-15);
    CHECK_NEAR(aggregate_a->second.recursive_weight, 4.0, 1e-15);
    CHECK(aggregate_a->second.recursive);
    CHECK_NEAR(aggregate_b->second.inclusive_weight, 4.0, 1e-15);

    // Non-recursive part of the trie keeps total self time conserved.
    double self_total = 0.0;
    for (const auto& item : tree.flatSelfWeights()) {
        self_total += item.second;
    }
    CHECK_NEAR(self_total, 6.0, 1e-15);
}

TEST_CASE(tree_mutual_recursion_no_double_count) {
    profmerge::ProfileTree tree;
    tree.addSample(makeSample({physical("A"), physical("B"), physical("A")}, 7.0));

    CHECK(tree.checkInvariants().ok);
    const profmerge::ProfileTree::Node* first_a = findPath(tree, std::vector<std::string>{"A"});
    const profmerge::ProfileTree::Node* b = findPath(tree, std::vector<std::string>{"A", "B"});
    const profmerge::ProfileTree::Node* second_a = findPath(tree, std::vector<std::string>{"A", "B", "A"});
    CHECK(first_a != nullptr && b != nullptr && second_a != nullptr);
    CHECK(second_a->recursive_occurrence);
    CHECK(!b->recursive_occurrence);
    CHECK_NEAR(second_a->recursive_weight, 7.0, 1e-15);

    auto functions = tree.aggregateByFunction();
    CHECK_NEAR(functions.at("A").inclusive_weight, 7.0, 1e-15);
    CHECK_NEAR(functions.at("B").inclusive_weight, 7.0, 1e-15);
    CHECK_NEAR(functions.at("A").self_weight, 7.0, 1e-15);

    double inclusive_total = 0.0;
    for (const auto& item : tree.flatInclusiveWeights()) {
        inclusive_total += item.second;
    }
    CHECK_NEAR(inclusive_total, 14.0, 1e-15);
}

TEST_CASE(tree_inline_expanded_vs_collapsed_total_conserved) {
    FoldedSample sample;
    sample.weight = 9.0;
    sample.frames.push_back(physicalWithInline("main", "helper_inline"));
    sample.frames.push_back(physicalWithInline("work", "loop_inline"));

    profmerge::ProfileTree expanded(InlineView::Expanded);
    expanded.addSample(sample);
    profmerge::ProfileTree collapsed(InlineView::Collapsed);
    collapsed.addSample(sample);

    CHECK(expanded.checkInvariants().ok);
    CHECK(collapsed.checkInvariants().ok);
    CHECK_NEAR(expanded.totalWeight(), 9.0, 1e-15);
    CHECK_NEAR(collapsed.totalWeight(), 9.0, 1e-15);

    const profmerge::ProfileTree::Node* inline_node =
            findPath(expanded, std::vector<std::string>{"helper_inline"});
    const profmerge::ProfileTree::Node* main_node =
            findPath(expanded, std::vector<std::string>{"helper_inline", "main"});
    CHECK(inline_node != nullptr && main_node != nullptr);
    CHECK_NEAR(inline_node->inclusive_weight, 9.0, 1e-15);
    CHECK_NEAR(main_node->inclusive_weight, 9.0, 1e-15);
    CHECK_EQ(expanded.nodeCount(), 5u);  // root + 4 frame entities
    CHECK_EQ(collapsed.nodeCount(), 3u);  // root + 2 physical frames

    auto collapsed_functions = collapsed.aggregateByFunction();
    CHECK(collapsed_functions.find("helper_inline") ==
          collapsed_functions.end());
    CHECK_NEAR(collapsed_functions.at("main").inclusive_weight, 9.0, 1e-15);
    CHECK_NEAR(collapsed_functions.at("work").inclusive_weight, 9.0, 1e-15);
}

TEST_CASE(tree_parser_folded_text) {
    const std::string text =
            "# comment line\n"
            "main[main.cc:1];foo|bar[bar.cc:42] 3\n"
            "main[main.cc:1];qux 2\n"
            "escaped\\|name|leaf 1\n";

    std::vector<FoldedSample> samples = profmerge::parseFolded(text);
    CHECK_EQ(samples.size(), 3u);
    CHECK_EQ(samples[0].frames.size(), 2u);
    CHECK_EQ(samples[0].frames[0].function, std::string("main"));
    CHECK_EQ(samples[0].frames[0].file, std::string("main.cc"));
    CHECK_EQ(samples[0].frames[0].line, 1);
    CHECK_EQ(samples[0].frames[1].inline_frames.size(), 1u);
    CHECK_EQ(samples[0].frames[1].inline_frames[0].function,
              std::string("foo"));
    CHECK_EQ(samples[0].frames[1].function, std::string("bar"));
    CHECK_EQ(samples[0].frames[1].file, std::string("bar.cc"));
    CHECK_EQ(samples[0].frames[1].line, 42);
    CHECK_NEAR(samples[0].weight, 3.0, 1e-15);
    CHECK_NEAR(samples[1].weight, 2.0, 1e-15);
    CHECK_NEAR(samples[2].weight, 1.0, 1e-15);
    CHECK_EQ(samples[2].frames[0].inline_frames.size(), 1u);
    CHECK_EQ(samples[2].frames[0].inline_frames[0].function,
              std::string("escaped|name"));
    CHECK_EQ(samples[2].frames[0].function, std::string("leaf"));

    profmerge::ProfileTree tree;
    for (const FoldedSample& sample : samples) {
        tree.addSample(sample);
    }
    CHECK(tree.checkInvariants().ok);
    CHECK_NEAR(tree.totalWeight(), 6.0, 1e-15);
}

TEST_CASE(tree_flat_paths_are_canonical) {
    profmerge::ProfileTree tree;
    tree.addSample(makeSample({physical("A"), physical("B")}, 1.0));
    tree.addSample(makeSample({physical("A"), physical("B")}, 4.0));
    tree.addSample(makeSample({physical("A"), physical("C")}, 2.0));

    auto inclusive = tree.flatInclusiveWeights();
    auto self = tree.flatSelfWeights();
    CHECK_NEAR(inclusive.at("A;B"), 5.0, 1e-15);
    CHECK_NEAR(inclusive.at("A;C"), 2.0, 1e-15);
    CHECK_NEAR(self.at("A;B"), 5.0, 1e-15);
    CHECK_NEAR(self.at("A"), 0.0, 1e-15);
}

TEST_CASE(tree_parser_escaped_frame_separator) {
    // An escaped ';' stays inside a single frame name rather than splitting.
    const std::string text = "weird\\;fn;leaf 4\n";
    std::vector<FoldedSample> samples = profmerge::parseFolded(text);
    CHECK_EQ(samples.size(), 1u);
    CHECK_EQ(samples[0].frames.size(), 2u);
    CHECK_EQ(samples[0].frames[0].function, std::string("weird;fn"));
    CHECK_EQ(samples[0].frames[1].function, std::string("leaf"));
    CHECK_NEAR(samples[0].weight, 4.0, 1e-15);

    profmerge::ProfileTree tree;
    tree.addSample(samples[0]);
    CHECK(tree.checkInvariants().ok);
    CHECK_NEAR(tree.totalWeight(), 4.0, 1e-15);

    auto flat = tree.flatInclusiveWeights();
    auto found = flat.find("weird\\;fn;leaf");
    CHECK(found != flat.end());
    CHECK_NEAR(found->second, 4.0, 1e-15);
}
