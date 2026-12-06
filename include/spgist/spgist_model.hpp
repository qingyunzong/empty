// SPDX-License-Identifier: MIT
//
// spgist_model.hpp - SP-GiST tree node model and the abstract operation
// contract implemented by a point-quadtree opclass.
//
// The interface mirrors the PostgreSQL SP-GiST opclass API
// (choose / picksplit / inner_consistent / leaf_consistent) and the
// allTheSame inner-tuple protocol described in the SP-GiST documentation:
// when picksplit cannot spread the leaf tuples over distinct prefix nodes,
// the core marks the inner tuple allTheSame, gives every fixed slot the same
// (equivalent) label space, distributes tuples evenly, and forces both
// choose-routing and consistency scans to treat all slots as equivalent.

#pragma once

#include "spgist/geometry.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace spgist {

struct Node;
struct LeafNode;
struct InnerNode;

using NodePtr = std::unique_ptr<Node>;

// Base class for the two SP-GiST node kinds.  Leaf pages hold a group of
// leaf tuples (points) belonging to one partition region; inner nodes hold a
// prefix label (the split centroid) and exactly kQuadrantCount fixed slots.
struct Node {
    enum class Kind : std::uint8_t { Leaf, Inner };

    Kind kind = Kind::Leaf;

    virtual ~Node() = default;

    bool isLeaf() const { return kind == Kind::Leaf; }
    bool isInner() const { return kind == Kind::Inner; }
};

// A leaf page: the set of leaf tuples (indexed points) that currently share
// one partition region.  The engine keeps leaf size <= leafCapacity except
// for the transient moment just before a split.
struct LeafNode final : Node {
    std::vector<Point2> tuples;

    LeafNode() { kind = Kind::Leaf; }
    explicit LeafNode(std::vector<Point2> points) : tuples(std::move(points)) {
        kind = Kind::Leaf;
    }
};

// An inner node: prefix label + fixed quadrant slots.  When allTheSame is
// set the prefix does not discriminate the slots: the tuples were dispersed
// round-robin over all four equivalent slots and every query must visit all
// of them.  chooseCursor drives deterministic balanced routing of later
// inserts into an allTheSame node (the embedded equivalent of the SP-GiST
// core choosing a random equivalent child).
struct InnerNode final : Node {
    Point2 prefix;
    bool allTheSame = false;
    std::array<NodePtr, kQuadrantCount> child;
    std::uint64_t chooseCursor = 0;

    InnerNode() { kind = Kind::Inner; }

    std::size_t liveSlots() const {
        std::size_t count = 0;
        for (const NodePtr& slot : child) {
            if (slot) {
                ++count;
            }
        }
        return count;
    }
};

// The spatial predicate carried by a scan.  k-NN order-by-distance scans use
// the dedicated distance_bounds() hook instead of this predicate.
enum class QueryKind : std::uint8_t {
    ExactPoint,
    BoxRange,
    PolygonContains
};

struct SpatialQuery {
    QueryKind kind = QueryKind::ExactPoint;
    Point2 point;
    Box box;
    // Non-owning; the referenced polygon must outlive the query/traversal.
    const Polygon* polygon = nullptr;

    static SpatialQuery exactPoint(const Point2& target) {
        SpatialQuery query;
        query.kind = QueryKind::ExactPoint;
        query.point = target;
        return query;
    }

    static SpatialQuery boxRange(const Box& range) {
        SpatialQuery query;
        query.kind = QueryKind::BoxRange;
        query.box = range;
        return query;
    }

    static SpatialQuery polygonContains(const Polygon& poly) {
        SpatialQuery query;
        query.kind = QueryKind::PolygonContains;
        query.polygon = &poly;
        return query;
    }
};

// ---------------------------------------------------------------------------
// SP-GiST operation contract (the four required abstract operations).
// ---------------------------------------------------------------------------

// Input for choose(): an inserted key and the inner node it is descending
// through.  The node is mutable because the allTheSame balancing policy
// advances its round-robin cursor.
struct ChooseInput {
    Point2 key;
    InnerNode& node;
};

// Output for choose(): the fixed slot number (quadrant) to descend into.
// Mirrors SpGistChooseResult.resultType == spgMatchNode + nodeN.
struct ChooseOutput {
    int nodeNumber = 0;
};

// Input for picksplit(): the full tuple set of an overflowing leaf page.
struct PickSplitInput {
    const std::vector<Point2>& tuples;
};

// Output for picksplit(): the new prefix, the allTheSame flag and the tuple
// assignment to each of the four fixed slots.  For a normal split the
// buckets are quadrant partitions around the centroid; for an allTheSame
// split the buckets are the round-robin even dispersion.
struct PickSplitOutput {
    Point2 prefix;
    bool allTheSame = false;
    std::array<std::vector<Point2>, kQuadrantCount> buckets;
    std::array<bool, kQuadrantCount> used{};
};

// Input for inner_consistent(): decide which child slots of an inner node can
// contain tuples satisfying the query.
struct InnerConsistentInput {
    const InnerNode& node;
    const SpatialQuery& query;
};

// Output for inner_consistent(): visit[q] requests traversal of slot q.
struct InnerConsistentOutput {
    std::array<bool, kQuadrantCount> visit{};
};

// Input for leaf_consistent(): the leaf tuple under test and the query.
struct LeafConsistentInput {
    const Point2& tuple;
    const SpatialQuery& query;
};

// Abstract SP-GiST opclass interface.  PointQuadtreeOperations is the
// concrete Point Quadtree implementation; the PointQuadtree engine drives
// insertion, deletion and scanning through this interface.
class ISpGiSTOperations {
public:
    virtual ~ISpGiSTOperations() = default;

    // Choose the child slot for an inserted key at an inner node.
    virtual ChooseOutput choose(ChooseInput& input) const = 0;

    // Split an overflowing leaf page: centroid quadrant partition, with the
    // allTheSame + round-robin fallback for piles of identical keys.
    virtual PickSplitOutput picksplit(const PickSplitInput& input) const = 0;

    // Report which inner slots are consistent with a spatial query.
    virtual InnerConsistentOutput inner_consistent(
        const InnerConsistentInput& input) const = 0;

    // Exact predicate test for a leaf tuple.
    virtual bool leaf_consistent(const LeafConsistentInput& input) const = 0;

    // Order-by-distance hook used by the best-first k-NN scan: for every
    // slot return a lower bound on the distance from the query origin to any
    // tuple in that slot's subtree.  Mirrors SpGistInnerConsistentOut
    // distances[] in PostgreSQL's ordered SP-GiST scan.
    virtual std::array<double, kQuadrantCount> distance_bounds(
        const InnerNode& node, const Point2& origin) const = 0;
};

}  // namespace spgist
