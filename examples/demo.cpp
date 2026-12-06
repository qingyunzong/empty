// SPDX-License-Identifier: MIT
//
// demo.cpp - Short embedding/usage walkthrough of the SP-GiST Point
// Quadtree engine (insert, allTheSame duplicates, point/range/polygon
// queries, streaming k-NN, deletion and self-validation).

#include <spgist/spgist.hpp>

#include <cstdio>
#include <vector>

using namespace spgist;

int main() {
    PointQuadtree tree(8);

    // A small city-like point set plus a dense pile of identical sensors.
    const std::vector<Point2> city{
        Point2{10, 10}, Point2{40, 12}, Point2{12, 40}, Point2{44, 42},
        Point2{25, 25}, Point2{30, 20}, Point2{20, 30}};
    for (const Point2& p : city) tree.insert(p);
    for (int i = 0; i < 5000; ++i) tree.insert(Point2{25.0, 25.0});

    const ValidationReport report = tree.validate();
    std::printf("after insert: %s\n", report.describe().c_str());
    const TreeStats stats = tree.stats();
    std::printf("stats: points=%zu nodes=%zu inner=%zu allTheSame=%zu "
                "maxDepth=%zu\n",
                stats.totalPoints, stats.nodeCount, stats.innerCount,
                stats.allTheSameCount, stats.maxDepthEdges);

    std::printf("\npoint query (25,25): %zu tuples\n",
                tree.pointQuery(Point2{25, 25}).size());

    const Box downtown{15, 15, 35, 35};
    std::printf("\nrange query Box(15,15,35,35):\n");
    const std::vector<Point2> inBox = tree.rangeQuery(downtown);
    std::printf("  %zu tuples match (showing first 8):\n", inBox.size());
    for (std::size_t i = 0; i < inBox.size() && i < 8; ++i) {
        std::printf("  (%.1f, %.1f)\n", inBox[i].x, inBox[i].y);
    }

    const Polygon district{
        {Point2{0, 0}, Point2{50, 0}, Point2{50, 50}, Point2{0, 50}}};
    std::printf("\npolygon query square [0,50]^2: %zu points\n",
                tree.polygonQuery(district).size());

    std::printf("\nstreaming 5-NN around (26,24) via next():\n");
    KnnIterator knn = tree.knn(Point2{26.0, 24.0}, 5);
    for (std::size_t i = 0; i < 5; ++i) {
        std::optional<KnnHit> hit = knn.next();
        if (!hit.has_value()) break;
        std::printf("  #%zu (%.1f, %.1f) distanceSquared=%.4f\n", i + 1,
                    hit->point.x, hit->point.y, hit->distanceSquared);
    }

    const std::size_t removed = tree.eraseAll(Point2{25.0, 25.0});
    std::printf("\nerased %zu duplicate tuples; remaining size=%zu\n", removed,
                tree.size());
    std::printf("validate after deletion: %s\n",
                tree.validate().describe().c_str());
    return report.ok && tree.validate().ok ? 0 : 1;
}
