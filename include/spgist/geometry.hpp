// SPDX-License-Identifier: MIT
//
// geometry.hpp - minimal 2D geometry primitives for the SP-GiST point
// quadtree engine.  Header-only, C++17, no external dependencies.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace spgist {

// A 2D point with double precision coordinates.
struct Point2 {
    double x = 0.0;
    double y = 0.0;

    constexpr Point2() = default;
    constexpr Point2(double x_, double y_) : x(x_), y(y_) {}

    constexpr bool operator==(const Point2& other) const {
        return x == other.x && y == other.y;
    }
    constexpr bool operator!=(const Point2& other) const {
        return !(*this == other);
    }
};

// Squared Euclidean distance (the only distance used by the index).
inline double distanceSquared(const Point2& a, const Point2& b) {
    const double dx = a.x - b.x;
    const double dy = a.y - b.y;
    return dx * dx + dy * dy;
}

inline double euclideanDistance(const Point2& a, const Point2& b) {
    return std::sqrt(distanceSquared(a, b));
}

// Fixed SP-GiST quadtree slot order: 0=NE, 1=NW, 2=SW, 3=SE.
// The numbering is deliberately stable because it is the on-disk-like
// "node label" space of the inner node.
enum class Quadrant : int {
    NE = 0,
    NW = 1,
    SW = 2,
    SE = 3
};

constexpr std::size_t kQuadrantCount = 4;

inline int quadrantSlot(Quadrant quadrant) {
    return static_cast<int>(quadrant);
}

// Classify a point against the prefix (split centroid) using the exact tie
// convention of PostgreSQL's SP-GiST point quadtree getQuadrant():
//   x == centroid.x  -> east slots (NE/SE)
//   y == centroid.y  -> north slots (NE/NW)
// The convention is shared by choose(), picksplit() and the invariant
// checker so that every routed tuple provably belongs to its slot region.
inline Quadrant quadrantOf(const Point2& point, const Point2& centroid) {
    if (point.x >= centroid.x) {
        return (point.y >= centroid.y) ? Quadrant::NE : Quadrant::SE;
    }
    return (point.y >= centroid.y) ? Quadrant::NW : Quadrant::SW;
}

// The closed/strict half-space region represented by one quadrant slot.
// It is the exact predicate inverse of quadrantOf().
inline bool pointInQuadrantRegion(const Point2& point,
                                  Quadrant quadrant,
                                  const Point2& centroid) {
    switch (quadrant) {
        case Quadrant::NE:
            return point.x >= centroid.x && point.y >= centroid.y;
        case Quadrant::NW:
            return point.x < centroid.x && point.y >= centroid.y;
        case Quadrant::SW:
            return point.x < centroid.x && point.y < centroid.y;
        case Quadrant::SE:
            return point.x >= centroid.x && point.y < centroid.y;
    }
    return false;
}

// Axis-aligned bounding rectangle (Bounding Box).  Coordinates are ordered
// (xmin <= xmax, ymin <= ymax); use fromCorners() for unordered corners.
struct Box {
    double xmin = 0.0;
    double ymin = 0.0;
    double xmax = 0.0;
    double ymax = 0.0;

    constexpr Box() = default;
    constexpr Box(double xmin_, double ymin_, double xmax_, double ymax_)
        : xmin(xmin_), ymin(ymin_), xmax(xmax_), ymax(ymax_) {}

    static Box fromCorners(const Point2& a, const Point2& b) {
        return Box(std::min(a.x, b.x), std::min(a.y, b.y),
                   std::max(a.x, b.x), std::max(a.y, b.y));
    }

    bool contains(const Point2& point) const {
        return point.x >= xmin && point.x <= xmax &&
               point.y >= ymin && point.y <= ymax;
    }

    bool intersects(const Box& other) const {
        return !(other.xmax < xmin || other.xmin > xmax ||
                 other.ymax < ymin || other.ymin > ymax);
    }

    // Squared minimum distance from a point to the box (0 when inside).
    // Used as a generic geometric helper / sanity utility.
    double distanceSquaredTo(const Point2& point) const {
        double dx = 0.0;
        double dy = 0.0;
        if (point.x < xmin) {
            dx = xmin - point.x;
        } else if (point.x > xmax) {
            dx = point.x - xmax;
        }
        if (point.y < ymin) {
            dy = ymin - point.y;
        } else if (point.y > ymax) {
            dy = point.y - ymax;
        }
        return dx * dx + dy * dy;
    }
};

// Conservative inner-consistency test for a box query: does the query box
// overlap the half-space region of the given quadrant slot?  Boundary rules
// mirror pointInQuadrantRegion() exactly.
inline bool boxIntersectsQuadrant(const Box& box,
                                  Quadrant quadrant,
                                  const Point2& centroid) {
    switch (quadrant) {
        case Quadrant::NE:
            return box.xmax >= centroid.x && box.ymax >= centroid.y;
        case Quadrant::NW:
            return box.xmin < centroid.x && box.ymax >= centroid.y;
        case Quadrant::SW:
            return box.xmin < centroid.x && box.ymin < centroid.y;
        case Quadrant::SE:
            return box.xmax >= centroid.x && box.ymin < centroid.y;
    }
    return false;
}

// Squared lower-bound distance from a query origin to a quadrant region.
// For the strict sides the boundary distance is used (the region is open
// on that side, so the boundary value is an infimum and remains a valid
// lower bound for best-first k-NN traversal).
inline double distanceSquaredToQuadrant(const Point2& origin,
                                       Quadrant quadrant,
                                       const Point2& centroid) {
    double dx = 0.0;
    double dy = 0.0;
    switch (quadrant) {
        case Quadrant::NE:
            if (origin.x < centroid.x) dx = centroid.x - origin.x;
            if (origin.y < centroid.y) dy = centroid.y - origin.y;
            break;
        case Quadrant::NW:
            if (origin.x >= centroid.x) dx = origin.x - centroid.x;
            if (origin.y < centroid.y) dy = centroid.y - origin.y;
            break;
        case Quadrant::SW:
            if (origin.x >= centroid.x) dx = origin.x - centroid.x;
            if (origin.y >= centroid.y) dy = origin.y - centroid.y;
            break;
        case Quadrant::SE:
            if (origin.x < centroid.x) dx = centroid.x - origin.x;
            if (origin.y >= centroid.y) dy = origin.y - centroid.y;
            break;
    }
    return dx * dx + dy * dy;
}

// Simple polygon expressed as an ordered ring of vertices.  Containment is
// the standard ray-casting (even-odd) test; it is the leaf-level filter for
// polygon queries.
struct Polygon {
    std::vector<Point2> vertices;

    Polygon() = default;
    explicit Polygon(std::vector<Point2> ring) : vertices(std::move(ring)) {}

    bool empty() const { return vertices.size() < 3; }

    Box boundingBox() const {
        if (vertices.empty()) {
            return Box();
        }
        double xmin = vertices.front().x;
        double ymin = vertices.front().y;
        double xmax = vertices.front().x;
        double ymax = vertices.front().y;
        for (const Point2& vertex : vertices) {
            xmin = std::min(xmin, vertex.x);
            ymin = std::min(ymin, vertex.y);
            xmax = std::max(xmax, vertex.x);
            ymax = std::max(ymax, vertex.y);
        }
        return Box(xmin, ymin, xmax, ymax);
    }

    bool contains(const Point2& point) const {
        const std::size_t count = vertices.size();
        if (count < 3) {
            return false;
        }
        bool inside = false;
        for (std::size_t i = 0; i < count; ++i) {
            const Point2& a = vertices[(i + count - 1) % count];
            const Point2& b = vertices[i];
            // Ray to +infinity along +x; the cross product compares the
            // edge crossing with the ray without constructing it.
            if ((b.y > point.y) != (a.y > point.y)) {
                const double crossingX =
                    a.x + (point.y - a.y) * (b.x - a.x) / (b.y - a.y);
                if (crossingX > point.x) {
                    inside = !inside;
                }
            }
        }
        return inside;
    }
};

}  // namespace spgist
