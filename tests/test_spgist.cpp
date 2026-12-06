// SPDX-License-Identifier: MIT
//
// test_spgist.cpp - Self-contained test suite for the SP-GiST Point
// Quadtree + allTheSame split engine.  No external test framework.
//
// Required coverage:
//   1. massive identical-coordinate piles trigger allTheSame and terminate;
//   2. extreme skew distributions keep tree depth controlled;
//   3. streaming k-NN matches a brute-force full scan 100%;
// plus the SP-GiST op contracts, range/polygon queries, physical deletion,
// empty-page reclamation, invariant self-check and randomized fuzzing.

#include <spgist/spgist.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace spgist;

namespace {

int g_checks = 0;
int g_failures = 0;

void reportCheck(bool condition, const char* expression,
                 const char* file, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "  CHECK FAILED %s:%d: %s\n", file, line,
                     expression);
    }
}

// Variadic so commas inside braced point literals (Point2{0, 0}) do not
// split the macro arguments.
#define CHECK(...) \
    reportCheck(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__, __FILE__, __LINE__)

void section(const char* name) {
    std::printf("\n[test] %s\n", name);
}

// Deterministic splitmix-style generator so tests are reproducible.
struct Rng {
    std::uint64_t state;
    explicit Rng(std::uint64_t seed = 0x9e3779b97f4a7c15ULL) : state(seed) {}

    std::uint64_t nextU64() {
        std::uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }

    double uniform(double low, double high) {
        const double unit =
            static_cast<double>(nextU64() >> 11) /
            static_cast<double>(std::uint64_t(1) << 53);
        return low + unit * (high - low);
    }

    std::size_t pick(std::size_t count) {
        return static_cast<std::size_t>(
            nextU64() % static_cast<std::uint64_t>(count == 0 ? 1 : count));
    }
};

std::vector<Point2> sortedPoints(std::vector<Point2> points) {
    std::sort(points.begin(), points.end(),
              [](const Point2& a, const Point2& b) {
                  if (a.x != b.x) return a.x < b.x;
                  return a.y < b.y;
              });
    return points;
}

bool samePointMultiset(const std::vector<Point2>& expected,
                       const std::vector<Point2>& actual) {
    if (expected.size() != actual.size()) {
        return false;
    }
    return sortedPoints(expected) == sortedPoints(actual);
}

struct BruteHit {
    Point2 point;
    double distanceSquared;
};

std::vector<BruteHit> bruteKnn(const std::vector<Point2>& points,
                               const Point2& origin) {
    std::vector<BruteHit> hits;
    hits.reserve(points.size());
    for (const Point2& point : points) {
        hits.push_back(BruteHit{point, distanceSquared(origin, point)});
    }
    std::sort(hits.begin(), hits.end(), [](const BruteHit& a,
                                           const BruteHit& b) {
        if (a.distanceSquared != b.distanceSquared) {
            return a.distanceSquared < b.distanceSquared;
        }
        if (a.point.x != b.point.x) {
            return a.point.x < b.point.x;
        }
        return a.point.y < b.point.y;
    });
    return hits;
}

void checkInvariants(const PointQuadtree& tree, const char* label) {
    ValidationReport report = tree.validate();
    if (!report.ok) {
        std::fprintf(stderr, "  invariant failure in %s:\n%s\n", label,
                     report.describe().c_str());
    }
    CHECK(report.ok);
    CHECK(tree.stats().totalPoints == tree.size());
}

// ---------------------------------------------------------------------------
// 1. Geometry + the four SP-GiST operation contracts.
// ---------------------------------------------------------------------------

void test_geometry_and_op_contracts() {
    section("geometry and SP-GiST operation contracts");

    const Point2 origin{0.0, 0.0};
    CHECK(quadrantOf(Point2{1.0, 1.0}, origin) == Quadrant::NE);
    CHECK(quadrantOf(Point2{0.0, 1.0}, origin) == Quadrant::NE);  // x tie
    CHECK(quadrantOf(Point2{1.0, 0.0}, origin) == Quadrant::NE);  // y tie
    CHECK(quadrantOf(Point2{0.0, 0.0}, origin) == Quadrant::NE);  // both tie
    CHECK(quadrantOf(Point2{-1.0, 1.0}, origin) == Quadrant::NW);
    CHECK(quadrantOf(Point2{-1.0, 0.0}, origin) == Quadrant::NW);  // y tie
    CHECK(quadrantOf(Point2{-1.0, -1.0}, origin) == Quadrant::SW);
    CHECK(quadrantOf(Point2{1.0, -1.0}, origin) == Quadrant::SE);
    CHECK(quadrantOf(Point2{0.0, -1.0}, origin) == Quadrant::SE);  // x tie

    Rng rng(11);
    for (std::size_t i = 0; i < 5000; ++i) {
        const Point2 p{rng.uniform(-100.0, 100.0),
                       rng.uniform(-100.0, 100.0)};
        const Quadrant q = quadrantOf(p, origin);
        CHECK(pointInQuadrantRegion(p, q, origin));
        std::size_t containing = 0;
        for (int slot = 0; slot < 4; ++slot) {
            if (pointInQuadrantRegion(p, static_cast<Quadrant>(slot), origin)) {
                ++containing;
            }
        }
        CHECK(containing == 1);
    }

    CHECK(boxIntersectsQuadrant(Box{10, 10, 20, 20}, Quadrant::NE, origin));
    CHECK(!boxIntersectsQuadrant(Box{10, 10, 20, 20}, Quadrant::NW, origin));
    CHECK(boxIntersectsQuadrant(Box{-20, -20, -10, -10}, Quadrant::SW, origin));
    CHECK(boxIntersectsQuadrant(Box{-1, -1, 1, 1}, Quadrant::NE, origin));
    CHECK(boxIntersectsQuadrant(Box{-1, -1, 1, 1}, Quadrant::NW, origin));
    CHECK(boxIntersectsQuadrant(Box{-1, -1, 1, 1}, Quadrant::SW, origin));
    CHECK(boxIntersectsQuadrant(Box{-1, -1, 1, 1}, Quadrant::SE, origin));
    // Single point exactly at the centroid belongs only to NE.
    CHECK(boxIntersectsQuadrant(Box{0, 0, 0, 0}, Quadrant::NE, origin));
    CHECK(!boxIntersectsQuadrant(Box{0, 0, 0, 0}, Quadrant::NW, origin));

    const Polygon square{
        {Point2{-10, -10}, Point2{10, -10}, Point2{10, 10}, Point2{-10, 10}}};
    CHECK(square.contains(Point2{0, 0}));
    CHECK(square.contains(Point2{9, 9}));
    CHECK(!square.contains(Point2{11, 0}));
    CHECK(!square.contains(Point2{0, 11}));

    const Polygon diamond{
        {Point2{0, 10}, Point2{10, 0}, Point2{0, -10}, Point2{-10, 0}}};
    CHECK(diamond.contains(Point2{1, 1}));
    CHECK(!diamond.contains(Point2{6, 6}));

    // Concave L-shape: [0,10]x[0,5] union [0,5]x[0,10].
    const Polygon ell{
        {Point2{0, 0}, Point2{10, 0}, Point2{10, 5}, Point2{5, 5},
         Point2{5, 10}, Point2{0, 10}}};
    CHECK(ell.contains(Point2{2, 2}));
    CHECK(ell.contains(Point2{7, 2}));
    CHECK(ell.contains(Point2{2, 8}));
    CHECK(!ell.contains(Point2{8, 8}));
    CHECK(!ell.contains(Point2{7, 7}));

    PointQuadtreeOperations ops;

    // picksplit: four points exactly one per quadrant around centroid (2,2).
    const std::vector<Point2> four{
        Point2{0, 0}, Point2{4, 0}, Point2{0, 4}, Point2{4, 4}};
    const PickSplitOutput split4 = ops.picksplit(PickSplitInput{four});
    CHECK(!split4.allTheSame);
    CHECK(split4.prefix == Point2{2.0, 2.0});
    std::size_t usedSlots = 0;
    for (std::size_t q = 0; q < kQuadrantCount; ++q) {
        if (split4.used[q]) {
            ++usedSlots;
            CHECK(split4.buckets[q].size() == 1);
        }
    }
    CHECK(usedSlots == 4);
    CHECK(split4.buckets[static_cast<std::size_t>(Quadrant::SW)][0] ==
          Point2{0, 0});
    CHECK(split4.buckets[static_cast<std::size_t>(Quadrant::SE)][0] ==
          Point2{4, 0});
    CHECK(split4.buckets[static_cast<std::size_t>(Quadrant::NW)][0] ==
          Point2{0, 4});
    CHECK(split4.buckets[static_cast<std::size_t>(Quadrant::NE)][0] ==
          Point2{4, 4});

    // picksplit: nine identical coordinates -> allTheSame + round robin.
    const Point2 duplicate{7.0, -3.0};
    std::vector<Point2> pile(9, duplicate);
    const PickSplitOutput splitSame = ops.picksplit(PickSplitInput{pile});
    CHECK(splitSame.allTheSame);
    std::size_t dispersed = 0;
    for (std::size_t q = 0; q < kQuadrantCount; ++q) {
        dispersed += splitSame.buckets[q].size();
        CHECK(splitSame.used[q]);
        for (const Point2& p : splitSame.buckets[q]) {
            CHECK(p == duplicate);
        }
    }
    CHECK(dispersed == 9);
    CHECK(splitSame.buckets[0].size() == 3);  // indices 0,4,8
    CHECK(splitSame.buckets[1].size() == 2);
    CHECK(splitSame.buckets[2].size() == 2);
    CHECK(splitSame.buckets[3].size() == 2);

    // choose on a normal node follows the centroid quadrant rule.
    InnerNode normal;
    normal.prefix = Point2{2.0, 2.0};
    ChooseInput chooseInput{Point2{0.0, 0.0}, normal};
    CHECK(ops.choose(chooseInput).nodeNumber ==
          static_cast<int>(Quadrant::SW));

    // choose on an allTheSame node round-robins across equivalent slots.
    InnerNode same;
    same.allTheSame = true;
    for (std::size_t q = 0; q < kQuadrantCount; ++q) {
        same.child[q] = std::make_unique<LeafNode>();
    }
    for (int expected = 0; expected < 8; ++expected) {
        ChooseInput input{duplicate, same};
        CHECK(ops.choose(input).nodeNumber == expected % 4);
    }

    // inner_consistent / leaf_consistent.
    InnerNode queryNode;
    queryNode.prefix = origin;
    const SpatialQuery boxQuery = SpatialQuery::boxRange(Box{-1, -1, 1, 1});
    const InnerConsistentOutput boxMask =
        ops.inner_consistent(InnerConsistentInput{queryNode, boxQuery});
    for (bool visit : boxMask.visit) {
        CHECK(visit);
    }
    const SpatialQuery pointQuery = SpatialQuery::exactPoint(Point2{-1, 1});
    const InnerConsistentOutput pointMask =
        ops.inner_consistent(InnerConsistentInput{queryNode, pointQuery});
    CHECK(pointMask.visit[static_cast<std::size_t>(Quadrant::NW)]);
    std::size_t maskCount = 0;
    for (bool visit : pointMask.visit) maskCount += visit ? 1 : 0;
    CHECK(maskCount == 1);

    InnerNode atsNode;
    atsNode.allTheSame = true;
    const InnerConsistentOutput atsMask =
        ops.inner_consistent(InnerConsistentInput{atsNode, pointQuery});
    for (bool visit : atsMask.visit) {
        CHECK(visit);
    }

    CHECK(ops.leaf_consistent(LeafConsistentInput{Point2{-1.0, 1.0}, pointQuery}));
    CHECK(!ops.leaf_consistent(LeafConsistentInput{Point2{2, 2}, pointQuery}));
    CHECK(ops.leaf_consistent(
        LeafConsistentInput{Point2{0.5, 0.5}, boxQuery}));
    CHECK(!ops.leaf_consistent(
        LeafConsistentInput{Point2{2.0, 0.0}, boxQuery}));
    const SpatialQuery polyQuery = SpatialQuery::polygonContains(square);
    CHECK(ops.leaf_consistent(
        LeafConsistentInput{Point2{3, 3}, polyQuery}));
    CHECK(!ops.leaf_consistent(
        LeafConsistentInput{Point2{11, 0}, polyQuery}));
}

// ---------------------------------------------------------------------------
// 2. Basic insert / point query / validation on a small tree.
// ---------------------------------------------------------------------------

void test_basic_crud() {
    section("basic insert, exact point query, validation");

    PointQuadtree tree(4);
    CHECK(tree.empty());
    CHECK(tree.validate().ok);
    CHECK(tree.pointQuery(Point2{1, 1}).empty());
    CHECK(!tree.contains(Point2{1, 1}));
    CHECK(!tree.erase(Point2{1, 1}));

    const std::vector<Point2> points{
        Point2{0, 0}, Point2{4, 0}, Point2{0, 4}, Point2{4, 4},
        Point2{2, 2}, Point2{1, 1}, Point2{3, 3}, Point2{-1, -1}};
    for (const Point2& p : points) {
        tree.insert(p);
    }
    CHECK(tree.size() == points.size());
    checkInvariants(tree, "basic crud");

    CHECK(tree.pointQuery(Point2{2, 2}).size() == 1);
    CHECK(tree.contains(Point2{2, 2}));
    CHECK(!tree.contains(Point2{99, 99}));

    const std::vector<Point2> inSquare =
        tree.rangeQuery(Box{0.0, 0.0, 4.0, 4.0});
    CHECK(inSquare.size() == 7);  // all except (-1,-1), boundary included
    const std::vector<Point2> tiny =
        tree.rangeQuery(Box{-0.5, -0.5, 0.5, 0.5});
    CHECK(tiny.size() == 1);
    CHECK(tiny.front() == Point2{0, 0});

    const Polygon bigSquare{
        {Point2{-100, -100}, Point2{100, -100}, Point2{100, 100},
         Point2{-100, 100}}};
    CHECK(tree.polygonQuery(bigSquare).size() == points.size());

    // k-NN on an empty tree is a clean end-of-stream.
    PointQuadtree emptyTree(8);
    auto emptyIt = emptyTree.knn(Point2{0, 0}, 5);
    CHECK(!emptyIt.next().has_value());
    CHECK(emptyIt.takeAll().empty());
}

// ---------------------------------------------------------------------------
// 3. Massive duplicate coordinates -> allTheSame anti-infinite-loop.
// ---------------------------------------------------------------------------

void test_massive_duplicates_all_the_same() {
    section("massive duplicate coordinates trigger allTheSame");

    const std::size_t n = 120000;
    const Point2 duplicate{1234.5, -678.25};

    auto started = std::chrono::steady_clock::now();
    PointQuadtree tree(8);
    for (std::size_t i = 0; i < n; ++i) {
        tree.insert(duplicate);
    }
    auto finished = std::chrono::steady_clock::now();
    const double elapsedMs =
        std::chrono::duration<double, std::milli>(finished - started).count();
    std::printf("  inserted %zu identical points in %.1f ms\n", n, elapsedMs);
    CHECK(elapsedMs < 10000.0);  // completes promptly: no split loop

    CHECK(tree.size() == n);
    checkInvariants(tree, "massive duplicates");

    const TreeStats stats = tree.stats();
    std::printf("  nodes=%zu inner=%zu leaves=%zu allTheSame=%zu "
                "maxDepth=%zu maxLeaf=%zu\n",
                stats.nodeCount, stats.innerCount, stats.leafCount,
                stats.allTheSameCount, stats.maxDepthEdges,
                stats.maxLeafSize);
    CHECK(stats.allTheSameCount > 100);
    CHECK(stats.maxDepthEdges <= 20);
    CHECK(stats.maxLeafSize <= tree.leafCapacity());

    CHECK(tree.rootNode() != nullptr);
    CHECK(tree.rootNode()->isInner());
    CHECK(static_cast<const InnerNode*>(tree.rootNode())->allTheSame);

    const std::vector<Point2> found = tree.pointQuery(duplicate);
    CHECK(found.size() == n);
    CHECK(tree.contains(duplicate));
    CHECK(!tree.contains(Point2{duplicate.x + 1.0, duplicate.y}));

    const std::vector<Point2> exactBox =
        tree.rangeQuery(Box{duplicate.x, duplicate.y, duplicate.x, duplicate.y});
    CHECK(exactBox.size() == n);
    CHECK(tree.rangeQuery(Box{duplicate.x + 1, duplicate.y + 1,
                              duplicate.x + 2, duplicate.y + 2})
              .empty());

    // The full distance stream over a duplicate pile is all zero-distance.
    KnnIterator stream = tree.knn(duplicate, 0);
    const std::vector<KnnHit> allHits = stream.takeAll();
    CHECK(allHits.size() == n);
    for (const KnnHit& hit : allHits) {
        CHECK(hit.point == duplicate);
        CHECK(hit.distanceSquared == 0.0);
    }
    CHECK(tree.nearest(duplicate, 37).size() == 37);

    // Non-integer exact-ish duplicate coordinates also converge safely.
    PointQuadtree floatTree(8);
    const Point2 floatDuplicate{0.1, 0.3};
    const std::size_t m = 20000;
    for (std::size_t i = 0; i < m; ++i) {
        floatTree.insert(floatDuplicate);
    }
    checkInvariants(floatTree, "float duplicates");
    CHECK(floatTree.stats().allTheSameCount > 10);
    CHECK(floatTree.pointQuery(floatDuplicate).size() == m);
    CHECK(floatTree.stats().maxDepthEdges <= 20);

    // Small explicit structural case: 5 identical keys with capacity 4.
    // First four fill the leaf; the fifth triggers the allTheSame split and
    // round-robin spreads [2,1,1,1] over four live slots.
    PointQuadtree small(4);
    const Point2 key{9.0, 9.0};
    for (int i = 0; i < 5; ++i) {
        small.insert(key);
    }
    checkInvariants(small, "small allTheSame structure");
    const Node* root = small.rootNode();
    CHECK(root->isInner());
    const InnerNode* inner = static_cast<const InnerNode*>(root);
    CHECK(inner->allTheSame);
    CHECK(inner->liveSlots() == 4);
    for (const NodePtr& slot : inner->child) {
        CHECK(slot && slot->isLeaf());
    }
    CHECK(small.stats().maxDepthEdges == 1);

    // Physical deletion of the whole duplicate pile reclaims the tree.
    CHECK(small.eraseAll(key) == 5);
    CHECK(small.size() == 0);
    CHECK(small.rootNode() == nullptr);
    CHECK(small.validate().ok);
    CHECK(small.pointQuery(key).empty());
}

// ---------------------------------------------------------------------------
// 4. Extreme skew distribution -> depth control + query correctness.
// ---------------------------------------------------------------------------

struct SkewDataset {
    std::string label;
    std::vector<Point2> points;
    std::size_t capacity;
};

SkewDataset buildSkewDatasets() {
    SkewDataset dataset;
    dataset.label = "mixed extreme skew";
    dataset.capacity = 16;
    Rng rng(20240607);

    // Dense moderate cluster.
    for (std::size_t i = 0; i < 120000; ++i) {
        dataset.points.emplace_back(rng.uniform(0.0, 1000.0),
                                    rng.uniform(0.0, 1000.0));
    }
    // Tight micro-cluster far from the origin.
    for (std::size_t i = 0; i < 20000; ++i) {
        dataset.points.emplace_back(500000.0 + rng.uniform(-1e-3, 1e-3),
                                    -500000.0 + rng.uniform(-1e-3, 1e-3));
    }
    // Exponential chain (powers of two along x), inserted after the cluster
    // so each split risks peeling a huge outlier side.
    for (int i = 0; i < 46; ++i) {
        dataset.points.emplace_back(std::pow(2.0, static_cast<double>(i)),
                                    0.0);
        dataset.points.emplace_back(-std::pow(2.0, static_cast<double>(i)),
                                    0.0);
    }
    // A handful of astronomical outliers.
    const double huge = 1.0e12;
    dataset.points.emplace_back(huge, huge);
    dataset.points.emplace_back(-huge, huge);
    dataset.points.emplace_back(huge, -huge);
    dataset.points.emplace_back(-huge, -huge);
    dataset.points.emplace_back(huge * 2.0, 0.0);
    dataset.points.emplace_back(0.0, -huge * 2.0);
    return dataset;
}

void test_skew_depth_control() {
    section("extreme skew distribution depth control");

    SkewDataset skew = buildSkewDatasets();
    PointQuadtree tree(skew.capacity);
    for (const Point2& p : skew.points) {
        tree.insert(p);
    }
    checkInvariants(tree, skew.label.c_str());
    TreeStats stats = tree.stats();
    std::printf("  [%s] n=%zu nodes=%zu depth=%zu ats=%zu maxLeaf=%zu\n",
                skew.label.c_str(), skew.points.size(), stats.nodeCount,
                stats.maxDepthEdges, stats.allTheSameCount, stats.maxLeafSize);
    CHECK(stats.maxDepthEdges <= 48);
    CHECK(stats.maxLeafSize <= skew.capacity);

    // Query correctness on the skewed tree against the retained model.
    Rng rng(777);
    for (std::size_t t = 0; t < 300; ++t) {
        const Point2& target = skew.points[rng.pick(skew.points.size())];
        const std::vector<Point2> hits = tree.pointQuery(target);
        bool found = false;
        for (const Point2& h : hits) {
            if (h == target) found = true;
        }
        CHECK(found);
    }
    for (std::size_t t = 0; t < 100; ++t) {
        const Point2 a{rng.uniform(-2e12, 2e12), rng.uniform(-2e12, 2e12)};
        const Point2 b{rng.uniform(-2e12, 2e12), rng.uniform(-2e12, 2e12)};
        const Box box = Box::fromCorners(a, b);
        std::vector<Point2> expected;
        for (const Point2& p : skew.points) {
            if (box.contains(p)) expected.push_back(p);
        }
        const std::vector<Point2> actual = tree.rangeQuery(box);
        CHECK(samePointMultiset(expected, actual));
    }

    // Deliberate exponential-spaced adversarial chain with a tiny page.
    PointQuadtree chain(8);
    std::vector<Point2> chainPoints;
    for (int i = 0; i < 64; ++i) {
        const Point2 p{std::pow(2.0, static_cast<double>(i)), 0.0};
        chain.insert(p);
        chainPoints.push_back(p);
    }
    checkInvariants(chain, "exponential chain");
    const TreeStats chainStats = chain.stats();
    std::printf("  [exponential chain] n=%zu depth=%zu nodes=%zu\n",
                chainPoints.size(), chainStats.maxDepthEdges,
                chainStats.nodeCount);
    CHECK(chainStats.maxDepthEdges <= 24);
    for (const Point2& p : chainPoints) {
        CHECK(chain.contains(p));
    }
    auto chainBrute = bruteKnn(chainPoints, Point2{0.0, 0.0});
    auto chainHits = chain.knn(Point2{0.0, 0.0}, 0).takeAll();
    CHECK(chainHits.size() == chainPoints.size());
    for (std::size_t i = 0; i < chainHits.size(); ++i) {
        CHECK(chainHits[i].distanceSquared == chainBrute[i].distanceSquared);
    }

    // Degenerate 1-D distribution (collinear integer line) with shuffled
    // insertion: centroid splits fan out two ways along x and depth stays
    // logarithmic in the number of points.
    const std::size_t lineN = 40000;
    std::vector<Point2> linePoints;
    linePoints.reserve(lineN);
    for (std::size_t i = 0; i < lineN; ++i) {
        linePoints.emplace_back(static_cast<double>(i), 0.0);
    }
    {
        std::vector<Point2> shuffled = linePoints;
        Rng shuffleRng(1234);
        for (std::size_t i = shuffled.size(); i > 1; --i) {
            const std::size_t j = shuffleRng.pick(i);
            std::swap(shuffled[i - 1], shuffled[j]);
        }
        PointQuadtree line(16);
        for (const Point2& p : shuffled) {
            line.insert(p);
        }
        checkInvariants(line, "shuffled collinear line");
        const TreeStats lineStats = line.stats();
        std::printf("  [collinear line shuffled] n=%zu depth=%zu\n", lineN,
                    lineStats.maxDepthEdges);
        CHECK(lineStats.maxDepthEdges <= 24);
        CHECK(line.rangeQuery(Box{1000.0, -1.0, 2000.0, 1.0}).size() == 1001);
        CHECK(line.rangeQuery(Box{-1.0e18, -1.0e18, 1.0e18, 1.0e18}).size() ==
              lineN);
    }

    // Adversarial monotone sequential insertion into a small leaf page.
    // SP-GiST is explicitly non-balanced: the centroid split chain length is
    // O(N/leafCapacity) for this access pattern.  Insertion is iterative (no
    // recursion blow-up), the tree validates and all queries stay correct;
    // a larger page keeps the chain inside a tight testable bound.
    {
        PointQuadtree seqLine(256);
        for (const Point2& p : linePoints) {
            seqLine.insert(p);
        }
        checkInvariants(seqLine, "sequential collinear line");
        const TreeStats seqStats = seqLine.stats();
        std::printf("  [collinear line sequential cap=256] n=%zu depth=%zu\n",
                    lineN, seqStats.maxDepthEdges);
        CHECK(seqStats.maxDepthEdges <= (2 * lineN) / 256 + 64);
        CHECK(seqLine.rangeQuery(Box{1000.0, -1.0, 2000.0, 1.0}).size() ==
              1001);
        CHECK(seqLine.rangeQuery(Box{-1.0e18, -1.0e18, 1.0e18, 1.0e18}).size() ==
              lineN);
    }
}

// ---------------------------------------------------------------------------
// 5. Range + polygon query correctness vs brute force.
// ---------------------------------------------------------------------------

void test_range_and_polygon_queries() {
    section("range and polygon queries vs brute force");

    const std::size_t n = 30000;
    Rng rng(424242);
    std::vector<Point2> points;
    points.reserve(n);
    PointQuadtree tree(16);
    for (std::size_t i = 0; i < n; ++i) {
        const Point2 p{rng.uniform(-1000.0, 1000.0),
                       rng.uniform(-1000.0, 1000.0)};
        points.push_back(p);
        tree.insert(p);
    }
    checkInvariants(tree, "range/polygon");

    for (std::size_t t = 0; t < 250; ++t) {
        const Point2 a{rng.uniform(-1100.0, 1100.0),
                       rng.uniform(-1100.0, 1100.0)};
        const Point2 b{rng.uniform(-1100.0, 1100.0),
                       rng.uniform(-1100.0, 1100.0)};
        const Box box = Box::fromCorners(a, b);
        std::vector<Point2> expected;
        for (const Point2& p : points) {
            if (box.contains(p)) expected.push_back(p);
        }
        const std::vector<Point2> actual = tree.rangeQuery(box);
        CHECK(samePointMultiset(expected, actual));
    }

    const Polygon triangles[]{
        Polygon{{Point2{-500, -500}, Point2{500, -500}, Point2{0, 500}}},
        Polygon{{Point2{-1000, 0}, Point2{0, 1000}, Point2{1000, 0},
                 Point2{0, -1000}}},
        Polygon{{Point2{-200, -200}, Point2{200, -200}, Point2{200, 200},
                 Point2{-200, 200}}},
        Polygon{{Point2{-900, -900}, Point2{-100, -900}, Point2{-100, -100},
                 Point2{-900, -100}}}};
    for (const Polygon& polygon : triangles) {
        std::vector<Point2> expected;
        for (const Point2& p : points) {
            if (polygon.contains(p)) expected.push_back(p);
        }
        const std::vector<Point2> actual = tree.polygonQuery(polygon);
        CHECK(samePointMultiset(expected, actual));
    }

    // Tiny leaf capacity forces deep-ish trees for the same query checks.
    PointQuadtree tiny(3);
    for (const Point2& p : points) {
        tiny.insert(p);
    }
    checkInvariants(tiny, "range/polygon cap=3");
    const Box wide{-2000, -2000, 2000, 2000};
    CHECK(tiny.rangeQuery(wide).size() == n);
    for (std::size_t t = 0; t < 40; ++t) {
        const Point2 a{rng.uniform(-1000.0, 1000.0),
                       rng.uniform(-1000.0, 1000.0)};
        const Point2 b{rng.uniform(-1000.0, 1000.0),
                       rng.uniform(-1000.0, 1000.0)};
        const Box box = Box::fromCorners(a, b);
        std::vector<Point2> expected;
        for (const Point2& p : points) {
            if (box.contains(p)) expected.push_back(p);
        }
        CHECK(samePointMultiset(expected, tiny.rangeQuery(box)));
    }
}

// ---------------------------------------------------------------------------
// 6. k-NN streaming iterator vs brute-force full scan (100% agreement).
// ---------------------------------------------------------------------------

void checkKnnAgreement(const PointQuadtree& tree,
                       const std::vector<Point2>& model,
                       const Point2& origin,
                       const char* label) {
    const std::vector<BruteHit> brute = bruteKnn(model, origin);
    CHECK(brute.size() == model.size());

    // Full stream: every tuple exactly once, distances in nondecreasing order
    // and element-wise identical to the brute-force sorted distance list.
    KnnIterator full = tree.knn(origin, 0);
    const std::vector<KnnHit> hits = full.takeAll();
    CHECK(hits.size() == model.size());
    std::vector<Point2> hitPoints;
    hitPoints.reserve(hits.size());
    double previous = -1.0;
    for (std::size_t i = 0; i < hits.size(); ++i) {
        CHECK(hits[i].distanceSquared >= previous);
        previous = hits[i].distanceSquared;
        CHECK(hits[i].distanceSquared == brute[i].distanceSquared);
        hitPoints.push_back(hits[i].point);
    }
    CHECK(samePointMultiset(model, hitPoints));

    // On-demand next() consumption must match the brute-force prefix.
    for (std::size_t k : {1UL, 2UL, 5UL, 17UL, 100UL}) {
        KnnIterator limited = tree.knn(origin, k);
        for (std::size_t i = 0; i < k && i < model.size(); ++i) {
            std::optional<KnnHit> hit = limited.next();
            CHECK(hit.has_value());
            if (hit.has_value()) {
                CHECK(hit->distanceSquared == brute[i].distanceSquared);
            }
        }
        CHECK(!limited.next().has_value() || k > model.size());
    }

    // Partial streaming: first next() is the global nearest without sorting.
    KnnIterator lazy = tree.knn(origin, 0);
    std::optional<KnnHit> first = lazy.next();
    CHECK(first.has_value());
    if (first.has_value()) {
        CHECK(first->distanceSquared == brute.front().distanceSquared);
        const std::vector<KnnHit> rest = lazy.takeAll();
        CHECK(rest.size() + 1 == model.size());
        for (std::size_t i = 0; i < rest.size(); ++i) {
            CHECK(rest[i].distanceSquared == brute[i + 1].distanceSquared);
        }
    }

    const std::vector<KnnHit> top10 = tree.nearest(origin, 10);
    CHECK(top10.size() == (model.size() >= 10 ? 10 : model.size()));
    for (std::size_t i = 0; i < top10.size(); ++i) {
        CHECK(top10[i].distanceSquared == brute[i].distanceSquared);
    }
    (void)label;
}

void test_knn_matches_bruteforce() {
    section("streaming k-NN vs brute-force full scan");

    // Dataset A: uniform random, small page so the heap traverses many
    // levels and quadrant lower bounds.
    {
        const std::size_t n = 50000;
        Rng rng(31337);
        std::vector<Point2> points;
        points.reserve(n);
        PointQuadtree tree(8);
        for (std::size_t i = 0; i < n; ++i) {
            points.emplace_back(rng.uniform(-500.0, 500.0),
                                rng.uniform(-500.0, 500.0));
            tree.insert(points.back());
        }
        checkInvariants(tree, "knn random");
        checkKnnAgreement(tree, points, Point2{0.0, 0.0}, "random-origin");
        checkKnnAgreement(tree, points, Point2{123.456, -789.123},
                          "off-grid-origin");
        checkKnnAgreement(tree, points, points.front(), "data-point-origin");
    }

    // Dataset B: huge duplicate pile plus a random fringe: ties everywhere.
    {
        std::vector<Point2> points;
        const Point2 dup{1.5, 2.5};
        for (std::size_t i = 0; i < 30000; ++i) points.push_back(dup);
        Rng rng(99);
        for (std::size_t i = 0; i < 5000; ++i) {
            points.emplace_back(rng.uniform(-100.0, 100.0),
                                rng.uniform(-100.0, 100.0));
        }
        PointQuadtree tree(8);
        for (const Point2& p : points) tree.insert(p);
        checkInvariants(tree, "knn duplicates");
        checkKnnAgreement(tree, points, dup, "duplicate-origin");
        checkKnnAgreement(tree, points, Point2{0.0, 0.0}, "dup-mixed-origin");
    }

    // Dataset C: skewed log-uniform coordinates.
    {
        const std::size_t n = 20000;
        Rng rng(271828);
        std::vector<Point2> points;
        points.reserve(n);
        PointQuadtree tree(4);
        for (std::size_t i = 0; i < n; ++i) {
            const double magnitude = std::pow(10.0, rng.uniform(-6.0, 6.0));
            const double signX = rng.nextU64() & 1ULL ? 1.0 : -1.0;
            const double signY = rng.nextU64() & 1ULL ? 1.0 : -1.0;
            points.emplace_back(signX * magnitude,
                                signY * magnitude * rng.uniform(0.0, 1.0));
            tree.insert(points.back());
        }
        checkInvariants(tree, "knn skew");
        checkKnnAgreement(tree, points, Point2{1.0, -1.0}, "skew-origin");
    }

    // k larger than the dataset just drains the stream.
    {
        PointQuadtree tree(4);
        tree.insert(Point2{0, 0});
        tree.insert(Point2{1, 1});
        const std::vector<KnnHit> hits = tree.nearest(Point2{0, 0}, 100);
        CHECK(hits.size() == 2);
        CHECK(hits[0].distanceSquared == 0.0);
        CHECK(hits[1].distanceSquared == 2.0);
    }
}

// ---------------------------------------------------------------------------
// 7. Physical deletion, empty leaf reclamation and randomized fuzz.
// ---------------------------------------------------------------------------

void test_erase_and_reclaim() {
    section("physical deletion and empty page reclamation");

    PointQuadtree tree(6);
    std::vector<Point2> model;
    Rng rng(5150);

    for (std::size_t i = 0; i < 400; ++i) {
        const Point2 p{rng.uniform(-10000.0, 10000.0),
                       rng.uniform(-10000.0, 10000.0)};
        model.push_back(p);
        tree.insert(p);
    }
    const Point2 dup{42.0, -42.0};
    for (std::size_t i = 0; i < 200; ++i) {
        model.push_back(dup);
        tree.insert(dup);
    }
    checkInvariants(tree, "erase setup");
    CHECK(tree.size() == model.size());

    CHECK(!tree.erase(Point2{1234567.0, 1234567.0}));

    // Delete one occurrence of every inserted tuple in shuffled order.
    // `targets` is the immutable insertion multiset; `model` is the
    // mutable brute-force expectation that loses one occurrence per erase,
    // so indexing the shrinking model with original indices would drift.
    std::vector<Point2> targets = model;
    for (std::size_t i = targets.size(); i > 1; --i) {
        const std::size_t j = rng.pick(i);
        std::swap(targets[i - 1], targets[j]);
    }

    const Box allSpace{-1.0e18, -1.0e18, 1.0e18, 1.0e18};
    for (std::size_t step = 0; step < targets.size(); ++step) {
        const Point2 target = targets[step];
        CHECK(tree.erase(target));
        // Remove one matching occurrence from the brute model.
        for (std::vector<Point2>::iterator it = model.begin();
             it != model.end(); ++it) {
            if (*it == target) {
                model.erase(it);
                break;
            }
        }
        if (step % 50 == 49) {
            checkInvariants(tree, "erase progress");
            const std::vector<Point2> actual = tree.rangeQuery(allSpace);
            CHECK(samePointMultiset(model, actual));
            CHECK(tree.size() == model.size());
        }
    }
    CHECK(model.empty());
    CHECK(tree.size() == 0);
    CHECK(tree.rootNode() == nullptr);
    CHECK(tree.validate().ok);
    CHECK(tree.rangeQuery(allSpace).empty());

    // eraseAll on a duplicate-heavy allTheSame tree reclaims everything.
    PointQuadtree dupTree(4);
    for (int i = 0; i < 500; ++i) dupTree.insert(dup);
    CHECK(dupTree.stats().allTheSameCount > 0);
    CHECK(dupTree.eraseAll(dup) == 500);
    CHECK(dupTree.rootNode() == nullptr);
    CHECK(dupTree.validate().ok);
}

void test_randomized_fuzz_small_domain() {
    section("randomized insert/query/erase fuzz on tiny domain");

    PointQuadtree tree(8);
    std::vector<Point2> model;
    Rng rng(20261207);
    const Box allSpace{-1000, -1000, 1000, 1000};

    for (std::size_t op = 0; op < 20000; ++op) {
        const int choice = static_cast<int>(rng.nextU64() % 10);
        const Point2 p{static_cast<double>(static_cast<int>(rng.pick(11)) - 5),
                       static_cast<double>(static_cast<int>(rng.pick(11)) - 5)};
        if (choice < 6) {
            tree.insert(p);
            model.push_back(p);
        } else if (choice < 8) {
            const bool removed = tree.erase(p);
            bool modelRemoved = false;
            for (std::vector<Point2>::iterator it = model.begin();
                 it != model.end(); ++it) {
                if (*it == p) {
                    model.erase(it);
                    modelRemoved = true;
                    break;
                }
            }
            CHECK(removed == modelRemoved);
        } else if (choice == 8) {
            const std::vector<Point2> actual = tree.rangeQuery(allSpace);
            CHECK(samePointMultiset(model, actual));
        } else {
            const std::vector<Point2> expected =
                [&] {
                    std::vector<Point2> out;
                    for (const Point2& q : model) {
                        if (q == p) out.push_back(q);
                    }
                    return out;
                }();
            CHECK(samePointMultiset(expected, tree.pointQuery(p)));
        }
        if (op % 2000 == 1999) {
            checkInvariants(tree, "small-domain fuzz");
            CHECK(tree.size() == model.size());
            const std::vector<Point2> actual = tree.rangeQuery(allSpace);
            CHECK(samePointMultiset(model, actual));
            if (!model.empty()) {
                checkKnnAgreement(tree, model,
                                  Point2{rng.uniform(-5.0, 5.0),
                                         rng.uniform(-5.0, 5.0)},
                                  "fuzz knn");
            }
        }
    }
    checkInvariants(tree, "fuzz final");
    CHECK(tree.size() == model.size());
    checkKnnAgreement(tree, model, Point2{0.0, 0.0}, "fuzz final knn");
}

// ---------------------------------------------------------------------------
// 8. Validator catches manually corrupted quadrant invariants.
// ---------------------------------------------------------------------------

void test_validator_negative_cases() {
    section("invariant self-check detects corruption");

    auto badRoot = std::make_unique<InnerNode>();
    badRoot->prefix = Point2{0.0, 0.0};
    badRoot->allTheSame = false;
    auto badLeaf = std::make_unique<LeafNode>();
    badLeaf->tuples.push_back(Point2{-1.0, -1.0});  // SW point in NE slot 0
    badRoot->child[static_cast<std::size_t>(Quadrant::NE)] =
        std::move(badLeaf);
    const ValidationReport bad = validateTree(badRoot.get(), 16);
    CHECK(!bad.ok);
    CHECK(!bad.errors.empty());
    bool mentionsInvariant = false;
    for (const std::string& error : bad.errors) {
        if (error.find("quadrant half-space invariant") != std::string::npos) {
            mentionsInvariant = true;
        }
    }
    CHECK(mentionsInvariant);

    auto goodRoot = std::make_unique<InnerNode>();
    goodRoot->prefix = Point2{0.0, 0.0};
    goodRoot->allTheSame = false;
    auto goodLeaf = std::make_unique<LeafNode>();
    goodLeaf->tuples.push_back(Point2{-1.0, -1.0});  // correctly in SW slot 2
    goodRoot->child[static_cast<std::size_t>(Quadrant::SW)] =
        std::move(goodLeaf);
    CHECK(validateTree(goodRoot.get(), 16).ok);

    auto emptyLeafRoot = std::make_unique<LeafNode>();
    const ValidationReport emptyLeaf = validateTree(emptyLeafRoot.get(), 16);
    CHECK(!emptyLeaf.ok);

    // An allTheSame node is exempt from the quadrant half-space check even
    // when its slot contains points that do not match the prefix quadrant.
    auto atsRoot = std::make_unique<InnerNode>();
    atsRoot->prefix = Point2{0.0, 0.0};
    atsRoot->allTheSame = true;
    auto weirdLeaf = std::make_unique<LeafNode>();
    weirdLeaf->tuples.push_back(Point2{100.0, 100.0});
    atsRoot->child[0] = std::move(weirdLeaf);
    CHECK(validateTree(atsRoot.get(), 16).ok);
}

}  // namespace

int main() {
    std::printf("SP-GiST Point Quadtree test suite (C++17)\n");

    test_geometry_and_op_contracts();
    test_basic_crud();
    test_massive_duplicates_all_the_same();
    test_skew_depth_control();
    test_range_and_polygon_queries();
    test_knn_matches_bruteforce();
    test_erase_and_reclaim();
    test_randomized_fuzz_small_domain();
    test_validator_negative_cases();

    std::printf("\n========================================\n");
    std::printf("checks=%d failures=%d\n", g_checks, g_failures);
    if (g_failures != 0) {
        std::printf("RESULT: FAILURE\n");
        return 1;
    }
    std::printf("RESULT: ALL TESTS PASSED\n");
    return 0;
}
