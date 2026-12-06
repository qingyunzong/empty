// SPDX-License-Identifier: MIT
//
// quadtree.hpp - Embeddable C++17 SP-GiST Point Quadtree with the
// allTheSame split engine, spatial scans, streaming k-NN and physical
// deletion with empty-page reclamation.  Header-only; no dependencies
// beyond the C++17 standard library.

#pragma once

#include "spgist/spgist_model.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <queue>
#include <string>
#include <utility>
#include <vector>

namespace spgist {

constexpr std::size_t kDefaultLeafCapacity = 16;

// Arithmetic mean of the leaf tuples, accumulated in long double and stored
// as double.  The stored (rounded) prefix is the exact value used by every
// classification, so split assignment and invariant checking agree.
inline Point2 centroidOf(const std::vector<Point2>& tuples) {
    long double sumX = 0.0L;
    long double sumY = 0.0L;
    for (const Point2& tuple : tuples) {
        sumX += static_cast<long double>(tuple.x);
        sumY += static_cast<long double>(tuple.y);
    }
    const long double count = static_cast<long double>(tuples.size());
    return Point2(static_cast<double>(sumX / count),
                  static_cast<double>(sumY / count));
}

// ---------------------------------------------------------------------------
// Concrete Point Quadtree SP-GiST opclass.
// ---------------------------------------------------------------------------

class PointQuadtreeOperations final : public ISpGiSTOperations {
public:
    // choose(): route an inserted key.  At a normal inner node this is the
    // centroid quadrant test.  At an allTheSame node the prefix carries no
    // discriminative meaning; the deterministic round-robin cursor balances
    // new tuples across the four equivalent slots (the engine-side analogue
    // of the SP-GiST core picking a random equivalent child).
    ChooseOutput choose(ChooseInput& input) const override {
        const Point2& key = input.key;
        InnerNode& node = input.node;

        if (node.allTheSame) {
            for (std::size_t attempt = 0; attempt < kQuadrantCount; ++attempt) {
                const std::size_t slot = static_cast<std::size_t>(
                    node.chooseCursor % static_cast<std::uint64_t>(kQuadrantCount));
                node.chooseCursor += 1;
                if (node.child[slot]) {
                    return ChooseOutput{static_cast<int>(slot)};
                }
            }
            const std::size_t slot = static_cast<std::size_t>(
                node.chooseCursor % static_cast<std::uint64_t>(kQuadrantCount));
            node.chooseCursor += 1;
            return ChooseOutput{static_cast<int>(slot)};
        }

        return ChooseOutput{quadrantSlot(quadrantOf(key, node.prefix))};
    }

    // picksplit(): centroid quadrant partition of an overflowing leaf.
    // When every tuple lands in the same quadrant AND all coordinates are
    // exactly identical, raise allTheSame and disperse the tuples with a
    // round-robin assignment over the four fixed slots.  This is the
    // termination guard against infinite recursive splitting of a pile of
    // duplicate keys.
    PickSplitOutput picksplit(const PickSplitInput& input) const override {
        const std::vector<Point2>& tuples = input.tuples;
        PickSplitOutput output;
        if (tuples.empty()) {
            return output;
        }

        output.prefix = centroidOf(tuples);
        const Point2& centroid = output.prefix;

        std::vector<Quadrant> quadrants(tuples.size());
        bool sameQuadrant = true;
        bool allIdentical = true;
        const Quadrant firstQuadrant = quadrantOf(tuples.front(), centroid);
        for (std::size_t i = 0; i < tuples.size(); ++i) {
            quadrants[i] = quadrantOf(tuples[i], centroid);
            if (quadrants[i] != firstQuadrant) {
                sameQuadrant = false;
            }
            if (!(tuples[i] == tuples.front())) {
                allIdentical = false;
            }
        }

        output.allTheSame = sameQuadrant && allIdentical;

        if (output.allTheSame) {
            for (std::size_t i = 0; i < tuples.size(); ++i) {
                const std::size_t slot = i % kQuadrantCount;
                output.buckets[slot].push_back(tuples[i]);
                output.used[slot] = true;
            }
        } else {
            for (std::size_t i = 0; i < tuples.size(); ++i) {
                const std::size_t slot =
                    static_cast<std::size_t>(quadrantSlot(quadrants[i]));
                output.buckets[slot].push_back(tuples[i]);
                output.used[slot] = true;
            }
        }
        return output;
    }

    // inner_consistent(): slot pruning for the three supported predicates.
    // allTheSame nodes always report all four slots because their prefix
    // does not bound the dispersed tuples.
    InnerConsistentOutput inner_consistent(
        const InnerConsistentInput& input) const override {
        const InnerNode& node = input.node;
        const SpatialQuery& query = input.query;
        InnerConsistentOutput output;

        if (node.allTheSame) {
            output.visit.fill(true);
            return output;
        }

        switch (query.kind) {
            case QueryKind::ExactPoint: {
                const Quadrant target = quadrantOf(query.point, node.prefix);
                output.visit[static_cast<std::size_t>(quadrantSlot(target))] = true;
                break;
            }
            case QueryKind::BoxRange: {
                for (std::size_t q = 0; q < kQuadrantCount; ++q) {
                    const Quadrant quadrant = static_cast<Quadrant>(q);
                    output.visit[q] =
                        boxIntersectsQuadrant(query.box, quadrant, node.prefix);
                }
                break;
            }
            case QueryKind::PolygonContains: {
                if (query.polygon == nullptr) {
                    output.visit.fill(true);
                    break;
                }
                const Box bounds = query.polygon->boundingBox();
                for (std::size_t q = 0; q < kQuadrantCount; ++q) {
                    const Quadrant quadrant = static_cast<Quadrant>(q);
                    output.visit[q] =
                        boxIntersectsQuadrant(bounds, quadrant, node.prefix);
                }
                break;
            }
        }
        return output;
    }

    // leaf_consistent(): exact tuple-level predicate.
    bool leaf_consistent(const LeafConsistentInput& input) const override {
        const Point2& tuple = input.tuple;
        const SpatialQuery& query = input.query;
        switch (query.kind) {
            case QueryKind::ExactPoint:
                return tuple == query.point;
            case QueryKind::BoxRange:
                return query.box.contains(tuple);
            case QueryKind::PolygonContains:
                return query.polygon != nullptr && query.polygon->contains(tuple);
        }
        return false;
    }

    // Ordered-scan lower bounds per slot (see KnnIterator).
    std::array<double, kQuadrantCount> distance_bounds(
        const InnerNode& node, const Point2& origin) const override {
        std::array<double, kQuadrantCount> bounds{};
        if (node.allTheSame) {
            bounds.fill(0.0);
            return bounds;
        }
        for (std::size_t q = 0; q < kQuadrantCount; ++q) {
            const Quadrant quadrant = static_cast<Quadrant>(q);
            bounds[q] = distanceSquaredToQuadrant(origin, quadrant, node.prefix);
        }
        return bounds;
    }
};

// ---------------------------------------------------------------------------
// Statistics and invariant self-check.
// ---------------------------------------------------------------------------

struct TreeStats {
    std::size_t totalPoints = 0;
    std::size_t nodeCount = 0;
    std::size_t innerCount = 0;
    std::size_t leafCount = 0;
    std::size_t allTheSameCount = 0;
    std::size_t maxDepthEdges = 0;
    std::size_t maxLeafSize = 0;
};

inline TreeStats collectTreeStats(const Node* root) {
    TreeStats stats;
    if (root == nullptr) {
        return stats;
    }
    std::vector<std::pair<const Node*, std::size_t>> stack;
    stack.emplace_back(root, 0);
    while (!stack.empty()) {
        const auto [node, depth] = stack.back();
        stack.pop_back();
        stats.nodeCount += 1;
        stats.maxDepthEdges = std::max(stats.maxDepthEdges, depth);
        if (node->isLeaf()) {
            const LeafNode& leaf = static_cast<const LeafNode&>(*node);
            stats.leafCount += 1;
            stats.totalPoints += leaf.tuples.size();
            stats.maxLeafSize = std::max(stats.maxLeafSize, leaf.tuples.size());
            continue;
        }
        const InnerNode& inner = static_cast<const InnerNode&>(*node);
        stats.innerCount += 1;
        if (inner.allTheSame) {
            stats.allTheSameCount += 1;
        }
        for (const NodePtr& child : inner.child) {
            if (child) {
                stack.emplace_back(child.get(), depth + 1);
            }
        }
    }
    return stats;
}

struct ValidationReport {
    bool ok = true;
    std::size_t nodesChecked = 0;
    std::size_t pointsChecked = 0;
    std::vector<std::string> errors;

    void addError(std::string message) {
        ok = false;
        errors.push_back(std::move(message));
    }

    std::string describe() const {
        std::string result;
        result += "validation ";
        result += ok ? "OK" : "FAILED";
        result += " (nodes=" + std::to_string(nodesChecked) +
                  ", points=" + std::to_string(pointsChecked) + ")";
        for (const std::string& error : errors) {
            result += "\n  - " + error;
        }
        return result;
    }
};

inline void collectSubtreePoints(const Node* node, std::vector<Point2>& out) {
    if (node == nullptr) {
        return;
    }
    if (node->isLeaf()) {
        const LeafNode& leaf = static_cast<const LeafNode&>(*node);
        out.insert(out.end(), leaf.tuples.begin(), leaf.tuples.end());
        return;
    }
    const InnerNode& inner = static_cast<const InnerNode&>(*node);
    for (const NodePtr& child : inner.child) {
        collectSubtreePoints(child.get(), out);
    }
}

// Verify the SP-GiST tree invariants:
//   * no reachable empty/oversized leaf pages;
//   * every inner node has at least one live slot;
//   * for EVERY non-allTheSame inner node, all descendant tuples of slot q
//     lie strictly inside the q quadrant half-space of the node prefix
//     (the core partition invariant).  allTheSame nodes are exempt because
//     their slots are intentionally equivalent and unconstrained.
inline ValidationReport validateTree(const Node* root,
                                     std::size_t leafCapacity) {
    ValidationReport report;
    if (root == nullptr) {
        return report;
    }

    std::vector<const Node*> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        const Node* node = stack.back();
        stack.pop_back();
        report.nodesChecked += 1;

        if (node->isLeaf()) {
            const LeafNode& leaf = static_cast<const LeafNode&>(*node);
            if (leaf.tuples.empty()) {
                report.addError("reachable empty leaf page");
            }
            if (leaf.tuples.size() > leafCapacity) {
                report.addError("leaf page exceeds leafCapacity");
            }
            for (const Point2& point : leaf.tuples) {
                report.pointsChecked += 1;
                if (!std::isfinite(point.x) || !std::isfinite(point.y)) {
                    report.addError("non-finite coordinate in leaf tuple");
                }
            }
            continue;
        }

        const InnerNode& inner = static_cast<const InnerNode&>(*node);
        if (inner.liveSlots() == 0) {
            report.addError("reachable inner node has no live child slots");
        }
        if (!std::isfinite(inner.prefix.x) || !std::isfinite(inner.prefix.y)) {
            report.addError("inner node has non-finite prefix");
        }

        for (std::size_t q = 0; q < kQuadrantCount; ++q) {
            const Node* child = inner.child[q].get();
            if (child == nullptr) {
                continue;
            }
            stack.push_back(child);

            if (inner.allTheSame) {
                continue;
            }

            const Quadrant quadrant = static_cast<Quadrant>(q);
            std::vector<Point2> descendants;
            collectSubtreePoints(child, descendants);
            for (const Point2& point : descendants) {
                if (!pointInQuadrantRegion(point, quadrant, inner.prefix)) {
                    report.addError(
                        "quadrant half-space invariant violated: slot " +
                        std::to_string(q) +
                        " prefix=(" + std::to_string(inner.prefix.x) + "," +
                        std::to_string(inner.prefix.y) +
                        ") point=(" + std::to_string(point.x) + "," +
                        std::to_string(point.y) + ")");
                }
            }
        }
    }
    return report;
}

// ---------------------------------------------------------------------------
// Streaming best-first k-NN iterator (min-heap / Priority Queue).
// ---------------------------------------------------------------------------

struct KnnHit {
    Point2 point;
    double distanceSquared = 0.0;
};

class PointQuadtree;

class KnnIterator {
public:
    KnnIterator(const PointQuadtree& tree, Point2 origin, std::size_t limit);

    // Produce the next nearest point, or std::nullopt when the stream is
    // exhausted (or the requested k has been delivered).  Expansion is lazy:
    // only the heap frontier needed for the next answer is touched.
    std::optional<KnnHit> next();

    // Drain up to count hits through next().
    std::vector<KnnHit> take(std::size_t count);

    // Drain the whole ordered stream (or the constructor k limit).
    std::vector<KnnHit> takeAll();

    std::size_t emitted() const { return emitted_; }

private:
    enum class EntryKind : std::uint8_t { Node, Point };

    struct Entry {
        double priority;
        std::uint64_t tieBreak;
        EntryKind kind;
        const Node* node;
        Point2 point;
    };

    // Min-heap ordering: smallest priority on top; unique tie-break keeps
    // the comparator strict-weak even for equal distances.
    struct EntryCompare {
        bool operator()(const Entry& a, const Entry& b) const {
            if (a.priority != b.priority) {
                return a.priority > b.priority;
            }
            return a.tieBreak > b.tieBreak;
        }
    };

    void pushNode(const Node* node, double lowerBoundSquared) {
        Entry entry{lowerBoundSquared, tieCounter_++, EntryKind::Node, node,
                    Point2{}};
        heap_.push(entry);
    }

    void pushPoint(const Point2& point, double exactDistanceSquared) {
        Entry entry{exactDistanceSquared, tieCounter_++, EntryKind::Point,
                    nullptr, point};
        heap_.push(entry);
    }

    const PointQuadtree* tree_;
    Point2 origin_;
    std::size_t limit_;
    std::size_t emitted_ = 0;
    std::uint64_t tieCounter_ = 0;
    std::priority_queue<Entry, std::vector<Entry>, EntryCompare> heap_;
};

// ---------------------------------------------------------------------------
// The embeddable Point Quadtree index.
// ---------------------------------------------------------------------------

class PointQuadtree {
public:
    explicit PointQuadtree(std::size_t leafCapacity = kDefaultLeafCapacity)
        : leafCapacity_(leafCapacity == 0 ? 1 : leafCapacity) {}

    PointQuadtree(const PointQuadtree&) = delete;
    PointQuadtree& operator=(const PointQuadtree&) = delete;

    // Insert one point tuple.  Duplicate coordinates are stored as distinct
    // tuples and are dispersed by the allTheSame machinery.
    void insert(const Point2& key);

    // Physically delete one tuple exactly equal to key (swap-remove inside
    // the leaf page).  Empty leaf pages and then empty inner nodes are
    // reclaimed bottom-up.  Returns true if a tuple was removed.
    bool erase(const Point2& key);

    // Delete every tuple exactly equal to key; returns the removed count.
    std::size_t eraseAll(const Point2& key);

    bool contains(const Point2& key) const;

    // Exact point lookup; returns every stored tuple equal to key (including
    // all duplicate copies).
    std::vector<Point2> pointQuery(const Point2& key) const;

    // Axis-aligned bounding box range query.
    std::vector<Point2> rangeQuery(const Box& range) const;

    // Polygon containment filter (ray casting at leaf level; the inner scan
    // prunes against the polygon bounding box and quadrant half-spaces).
    std::vector<Point2> polygonQuery(const Polygon& polygon) const;

    // Streaming distance-ordered k-NN iterator.  k == 0 means the full
    // order-by-distance stream.  The tree must not be mutated while the
    // iterator is alive.
    KnnIterator knn(const Point2& origin, std::size_t k = 0) const;

    // Convenience: collect the k nearest hits in distance order.
    std::vector<KnnHit> nearest(const Point2& origin, std::size_t k) const;

    std::size_t size() const { return pointCount_; }
    bool empty() const { return pointCount_ == 0; }
    std::size_t leafCapacity() const { return leafCapacity_; }
    const Node* rootNode() const { return root_.get(); }
    const PointQuadtreeOperations& operations() const { return operations_; }

    TreeStats stats() const { return collectTreeStats(root_.get()); }
    ValidationReport validate() const {
        return validateTree(root_.get(), leafCapacity_);
    }

private:
    friend class KnnIterator;

    std::size_t leafCapacity_;
    NodePtr root_;
    std::size_t pointCount_ = 0;
    PointQuadtreeOperations operations_;

    bool eraseFrom(NodePtr& slot, const Point2& key);
    std::vector<Point2> collect(const SpatialQuery& query) const;
};

// ---- PointQuadtree implementation ------------------------------------------

inline void PointQuadtree::insert(const Point2& key) {
    pointCount_ += 1;
    NodePtr* slot = &root_;
    for (;;) {
        if (*slot == nullptr) {
            *slot = std::make_unique<LeafNode>();
        }

        Node* node = slot->get();
        if (node->isLeaf()) {
            LeafNode* leaf = static_cast<LeafNode*>(node);
            leaf->tuples.push_back(key);
            if (leaf->tuples.size() > leafCapacity_) {
                PickSplitOutput split =
                    operations_.picksplit(PickSplitInput{leaf->tuples});
                auto inner = std::make_unique<InnerNode>();
                inner->prefix = split.prefix;
                inner->allTheSame = split.allTheSame;
                for (std::size_t q = 0; q < kQuadrantCount; ++q) {
                    if (split.used[q]) {
                        inner->child[q] =
                            std::make_unique<LeafNode>(std::move(split.buckets[q]));
                    }
                }
                // Replace the overflowing leaf page with the new inner node;
                // picksplit already redistributed the whole page (including
                // the just-inserted tuple) into the fixed slots.
                *slot = std::move(inner);
            }
            return;
        }

        InnerNode* inner = static_cast<InnerNode*>(node);
        ChooseInput input{key, *inner};
        const ChooseOutput choice = operations_.choose(input);
        const std::size_t slotIndex =
            static_cast<std::size_t>(choice.nodeNumber);
        slot = &inner->child[slotIndex];
    }
}

inline bool PointQuadtree::erase(const Point2& key) {
    const bool removed = eraseFrom(root_, key);
    if (removed) {
        pointCount_ -= 1;
    }
    return removed;
}

inline std::size_t PointQuadtree::eraseAll(const Point2& key) {
    std::size_t removed = 0;
    while (erase(key)) {
        removed += 1;
    }
    return removed;
}

inline bool PointQuadtree::eraseFrom(NodePtr& slot, const Point2& key) {
    if (!slot) {
        return false;
    }

    Node* node = slot.get();
    if (node->isLeaf()) {
        LeafNode* leaf = static_cast<LeafNode*>(node);
        std::vector<Point2>& tuples = leaf->tuples;
        for (std::size_t i = 0; i < tuples.size(); ++i) {
            if (tuples[i] == key) {
                tuples[i] = tuples.back();
                tuples.pop_back();
                if (tuples.empty()) {
                    // Reclaim the empty leaf page.
                    slot.reset();
                }
                return true;
            }
        }
        return false;
    }

    InnerNode* inner = static_cast<InnerNode*>(node);
    bool removed = false;

    if (!inner->allTheSame) {
        ChooseInput input{key, *inner};
        const ChooseOutput choice = operations_.choose(input);
        const std::size_t slotIndex =
            static_cast<std::size_t>(choice.nodeNumber);
        removed = eraseFrom(inner->child[slotIndex], key);
    } else {
        // The identical-key dispersion means the tuple may live in any
        // equivalent slot; search all of them.
        for (std::size_t q = 0; q < kQuadrantCount; ++q) {
            if (inner->child[q] && eraseFrom(inner->child[q], key)) {
                removed = true;
                break;
            }
        }
    }

    if (removed && inner->liveSlots() == 0) {
        // Reclaim the now-empty inner node as well.
        slot.reset();
    }
    return removed;
}

inline std::vector<Point2> PointQuadtree::collect(
    const SpatialQuery& query) const {
    std::vector<Point2> result;
    if (!root_) {
        return result;
    }

    std::vector<const Node*> stack;
    stack.push_back(root_.get());
    while (!stack.empty()) {
        const Node* node = stack.back();
        stack.pop_back();

        if (node->isLeaf()) {
            const LeafNode& leaf = static_cast<const LeafNode&>(*node);
            for (const Point2& tuple : leaf.tuples) {
                if (operations_.leaf_consistent(
                        LeafConsistentInput{tuple, query})) {
                    result.push_back(tuple);
                }
            }
            continue;
        }

        const InnerNode& inner = static_cast<const InnerNode&>(*node);
        const InnerConsistentOutput consistent =
            operations_.inner_consistent(InnerConsistentInput{inner, query});
        for (std::size_t q = 0; q < kQuadrantCount; ++q) {
            if (consistent.visit[q] && inner.child[q]) {
                stack.push_back(inner.child[q].get());
            }
        }
    }
    return result;
}

inline bool PointQuadtree::contains(const Point2& key) const {
    if (!root_) {
        return false;
    }
    return !pointQuery(key).empty();
}

inline std::vector<Point2> PointQuadtree::pointQuery(const Point2& key) const {
    return collect(SpatialQuery::exactPoint(key));
}

inline std::vector<Point2> PointQuadtree::rangeQuery(const Box& range) const {
    return collect(SpatialQuery::boxRange(range));
}

inline std::vector<Point2> PointQuadtree::polygonQuery(
    const Polygon& polygon) const {
    return collect(SpatialQuery::polygonContains(polygon));
}

inline KnnIterator PointQuadtree::knn(const Point2& origin,
                                       std::size_t k) const {
    return KnnIterator(*this, origin, k);
}

inline std::vector<KnnHit> PointQuadtree::nearest(const Point2& origin,
                                                  std::size_t k) const {
    KnnIterator iterator = knn(origin, k);
    return (k == 0) ? iterator.takeAll() : iterator.take(k);
}

// ---- KnnIterator implementation -------------------------------------------

inline KnnIterator::KnnIterator(const PointQuadtree& tree,
                                Point2 origin,
                                std::size_t limit)
    : tree_(&tree), origin_(origin), limit_(limit) {
    const Node* root = tree.rootNode();
    if (root != nullptr) {
        pushNode(root, 0.0);
    }
}

inline std::optional<KnnHit> KnnIterator::next() {
    if (limit_ != 0 && emitted_ >= limit_) {
        return std::nullopt;
    }

    while (!heap_.empty()) {
        Entry entry = heap_.top();
        heap_.pop();

        if (entry.kind == EntryKind::Point) {
            emitted_ += 1;
            return KnnHit{entry.point, entry.priority};
        }

        const Node* node = entry.node;
        if (node->isLeaf()) {
            const LeafNode& leaf = static_cast<const LeafNode&>(*node);
            for (const Point2& point : leaf.tuples) {
                pushPoint(point, distanceSquared(origin_, point));
            }
        } else {
            const InnerNode& inner = static_cast<const InnerNode&>(*node);
            const std::array<double, kQuadrantCount> bounds =
                tree_->operations().distance_bounds(inner, origin_);
            for (std::size_t q = 0; q < kQuadrantCount; ++q) {
                const Node* child = inner.child[q].get();
                if (child != nullptr) {
                    pushNode(child, bounds[q]);
                }
            }
        }
    }
    return std::nullopt;
}

inline std::vector<KnnHit> KnnIterator::take(std::size_t count) {
    std::vector<KnnHit> hits;
    for (std::size_t i = 0; i < count; ++i) {
        std::optional<KnnHit> hit = next();
        if (!hit.has_value()) {
            break;
        }
        hits.push_back(*hit);
    }
    return hits;
}

inline std::vector<KnnHit> KnnIterator::takeAll() {
    const std::size_t count =
        (limit_ == 0) ? std::numeric_limits<std::size_t>::max() : limit_;
    return take(count);
}

}  // namespace spgist
