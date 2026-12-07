#ifndef PROFMERGE_FOLDED_STACK_HPP
#define PROFMERGE_FOLDED_STACK_HPP

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace profmerge {

enum class InlineView {
    Expanded,
    Collapsed
};

// One physical frame together with the inline frames attributed to it.
// PhysicalFrame::inline_frames runs from the outermost inline callee to the
// innermost one, i.e. in call-stack order immediately above the physical fn.
struct PhysicalFrame {
    struct InlineFrame {
        std::string function;
        std::string file;
        int line = 0;
    };

    std::string function;
    std::string file;
    int line = 0;
    std::vector<InlineFrame> inline_frames;
};

struct FoldedSample {
    std::vector<PhysicalFrame> frames;
    double weight = 1.0;
};

struct InvariantReport {
    bool ok = true;
    int violated_node = -1;
    double expected = 0.0;
    double actual = 0.0;
    double tolerance = 0.0;
};

struct FunctionAggregate {
    std::string function;
    double inclusive_weight = 0.0;
    double self_weight = 0.0;
    double recursive_weight = 0.0;
    std::uint64_t hit_count = 0;
    bool recursive = false;
};

// Canonical prefix trie over folded, weighted call stacks. Each stack
// position is its own structural node, so inclusive_weight == self_weight +
// sum(children inclusive) holds at every node (including recursion). A frame
// whose identity already occurs on the root-to-node path is a recursive
// re-entry: it is flagged and, in aggregateByFunction(), counted only at its
// first occurrence, preventing per-sample double accumulation of total time.
class ProfileTree {
public:
    struct Node {
        int id = -1;
        int parent = -1;
        int depth = 0;

        // Frame identity at this tree position (inline chain applied).
        std::string function;
        std::string file;
        int line = 0;
        std::string canonical_key;

        double inclusive_weight = 0.0;
        double self_weight = 0.0;

        // Self time of samples whose leaf is a recursive re-entry: it is
        // assigned to the deepest first-occurrence node while remembering
        // the physical leaf function for function-level aggregation.
        std::map<std::string, double> leaf_self_weight;

        // Inclusive weight arriving through a recursive re-entry (the same
        // frame key already appears on the root-to-node path). It is a
        // subset of inclusive_weight and excluded again by function-level
        // aggregation so a sample never accumulates total time twice.
        double recursive_weight = 0.0;

        std::uint64_t hit_count = 0;
        bool recursive_occurrence = false;

        std::map<std::string, int> children;
    };

    explicit ProfileTree(InlineView view = InlineView::Expanded);

    InlineView view() const noexcept { return view_; }

    void addSample(const FoldedSample& sample);

    int rootId() const noexcept { return 0; }
    std::size_t nodeCount() const noexcept { return nodes_.size(); }
    const Node& node(int id) const { return nodes_.at(static_cast<std::size_t>(id)); }
    const std::vector<Node>& nodes() const noexcept { return nodes_; }
    const Node* findChild(int parent, const std::string& canonical_key) const;

    double totalWeight() const noexcept { return nodes_[0].inclusive_weight; }

    // Function-level aggregation; recursive nodes contribute their structural
    // weight exactly once so recursive cycles cannot inflate the totals.
    std::map<std::string, FunctionAggregate> aggregateByFunction() const;

    // Canonical path ("a;b;c") -> weight, for snapshot statistics.
    std::unordered_map<std::string, double> flatInclusiveWeights() const;
    std::unordered_map<std::string, double> flatSelfWeights() const;

    InvariantReport checkInvariants(double relative_eps = 1e-12) const;

    static std::string makeKey(const std::string& function,
                               const std::string& file, int line);

private:
    struct PathEntry {
        std::string function;
        std::string file;
        int line;
        std::string key;
    };

    int getOrCreate(int parent, const PathEntry& entry);
    bool keyOnPath(int start_node, const std::string& key) const;
    std::vector<PathEntry> expandView(const FoldedSample& sample) const;

    InlineView view_;
    std::vector<Node> nodes_;
};

// Text format, one sample per line:
//   frame[;frame...] [weight]
// where a frame is one or more '|'-separated entities, outermost inline
// callee first and the physical (leaf) entity last:
//   inline_fn[file:line]|...|physical_fn[file:line]
// ';' '|' and '\' are escaped as \; \| \\; blank lines and '#' comments
// are ignored. A missing weight defaults to 1.
std::vector<FoldedSample> parseFolded(const std::string& text);

}  // namespace profmerge

#endif
