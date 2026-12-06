#ifndef SPATIAL_HILBERT_SPATIAL_HILBERT_HPP
#define SPATIAL_HILBERT_SPATIAL_HILBERT_HPP

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace spatial_hilbert {

inline constexpr int kMaxOrder2D = 31;
inline constexpr int kMaxOrder3D = 20;
inline constexpr std::size_t kDefaultMaxRanges = 8;

using u64 = std::uint64_t;
using i64 = std::int64_t;

template <std::size_t Dim>
using Point = std::array<u64, Dim>;

struct Range {
  u64 lo = 0;
  u64 hi = 0;
};

template <std::size_t Dim>
struct Box {
  Point<Dim> min{};
  Point<Dim> max{};
};

template <std::size_t Dim>
struct QueryBox {
  std::array<i64, Dim> min{};
  std::array<i64, Dim> max{};
};

template <std::size_t Dim>
struct CircleQuery {
  Point<Dim> center{};
  u64 radius = 0;
};

enum class CurveKind {
  Hilbert,
  ZOrder
};

const char* libraryVersion() noexcept;

inline int maximumOrderForDimension(std::size_t dimension) {
  if (dimension == 2) {
    return kMaxOrder2D;
  }
  if (dimension == 3) {
    return kMaxOrder3D;
  }
  throw std::invalid_argument("spatial_hilbert supports only 2D and 3D coordinates");
}

inline void validateOrder(std::size_t dimension, int order) {
  const int maximum = maximumOrderForDimension(dimension);
  if (order < 0 || order > maximum) {
    throw std::invalid_argument("Hilbert order is outside the supported range");
  }
}

inline u64 gridSide(int order) noexcept {
  return u64{1} << order;
}

inline u64 gapSize(const Range& left, const Range& right) noexcept {
  if (right.lo <= left.hi) {
    return 0;
  }
  return right.lo - left.hi - 1;
}

inline std::vector<Range> coalesceRanges(std::vector<Range> ranges) {
  std::sort(ranges.begin(), ranges.end(), [](const Range& left, const Range& right) {
    return left.lo < right.lo;
  });

  std::vector<Range> result;
  result.reserve(ranges.size());
  for (const Range& range : ranges) {
    if (range.lo > range.hi) {
      throw std::invalid_argument("range has lo greater than hi");
    }
    if (result.empty() || range.lo > result.back().hi + 1) {
      result.push_back(range);
    } else {
      result.back().hi = std::max(result.back().hi, range.hi);
    }
  }
  return result;
}

// Greedy agglomerative budget merger. At every step the adjacent pair with
// the smallest numeric gap is unioned. Merging only adjacent sorted clusters
// preserves coverage and keeps every original interval inside a result.
inline std::vector<Range> mergeRangesByGap(std::vector<Range> ranges,
                                           std::size_t max_ranges) {
  if (max_ranges == 0) {
    throw std::invalid_argument("max_ranges must be at least one");
  }

  std::vector<Range> clusters = coalesceRanges(std::move(ranges));
  if (clusters.size() <= max_ranges) {
    return clusters;
  }

  struct Cluster {
    u64 lo;
    u64 hi;
    std::size_t previous;
    std::size_t next;
  };

  struct Edge {
    u64 gap;
    std::size_t left;
    std::size_t right;
  };

  struct EdgeCompare {
    bool operator()(const Edge& left, const Edge& right) const noexcept {
      if (left.gap != right.gap) {
        return left.gap < right.gap;
      }
      if (left.left != right.left) {
        return left.left < right.left;
      }
      return left.right < right.right;
    }
  };

  const std::size_t no_link = static_cast<std::size_t>(-1);
  std::vector<Cluster> nodes;
  nodes.reserve(clusters.size());
  for (std::size_t index = 0; index < clusters.size(); ++index) {
    nodes.push_back(Cluster{
        clusters[index].lo,
        clusters[index].hi,
        index == 0 ? no_link : index - 1,
        index + 1 == clusters.size() ? no_link : index + 1});
  }

  std::set<Edge, EdgeCompare> edges;
  for (std::size_t index = 0; index + 1 < nodes.size(); ++index) {
    edges.insert(Edge{gapSize(clusters[index], clusters[index + 1]), index, index + 1});
  }

  std::size_t cluster_count = nodes.size();
  while (cluster_count > max_ranges) {
    auto iterator = edges.begin();
    const Edge selected = *iterator;
    edges.erase(iterator);

    const std::size_t left = selected.left;
    const std::size_t right = selected.right;
    const std::size_t after_right = nodes[right].next;

    if (after_right != no_link) {
      const Range right_range{nodes[right].lo, nodes[right].hi};
      const Range after_range{nodes[after_right].lo, nodes[after_right].hi};
      edges.erase(Edge{gapSize(right_range, after_range), right, after_right});
    }

    nodes[left].hi = nodes[right].hi;
    nodes[right].previous = no_link;
    nodes[right].next = no_link;
    nodes[left].next = after_right;
    if (after_right != no_link) {
      nodes[after_right].previous = left;
      const Range left_range{nodes[left].lo, nodes[left].hi};
      const Range after_range{nodes[after_right].lo, nodes[after_right].hi};
      edges.insert(Edge{gapSize(left_range, after_range), left, after_right});
    }
    --cluster_count;
  }

  std::vector<Range> result;
  result.reserve(cluster_count);
  for (std::size_t current = 0; current != no_link; current = nodes[current].next) {
    result.push_back(Range{nodes[current].lo, nodes[current].hi});
  }
  return result;
}

inline void rotateHilbert2D(u64 side, u64& x, u64& y, int rx, int ry) noexcept {
  if (ry == 0) {
    if (rx != 0) {
      x = side - 1 - x;
      y = side - 1 - y;
    }
    std::swap(x, y);
  }
}

// Skilling's coarse-to-fine Gray-code rotation for the canonical 2D Hilbert
// curve. Order 31 uses 31 coordinate bits and a 62-bit Hilbert index.
inline u64 hilbert2DEncode(int order, u64 x, u64 y) {
  validateOrder(2, order);
  const u64 side = gridSide(order);
  if (x >= side || y >= side) {
    throw std::invalid_argument("2D Hilbert coordinate is outside its order grid");
  }

  u64 index = 0;
  for (int bit = order - 1; bit >= 0; --bit) {
    const u64 scale = u64{1} << bit;
    const int rx = (x & scale) != 0 ? 1 : 0;
    const int ry = (y & scale) != 0 ? 1 : 0;
    const int quadrant = (3 * rx) ^ ry;
    index += scale * scale * static_cast<u64>(quadrant);
    rotateHilbert2D(side, x, y, rx, ry);
  }
  return index;
}

inline Point<2> hilbert2DDecode(int order, u64 index) {
  validateOrder(2, order);
  const u64 code_count = u64{1} << (2 * order);
  if (index >= code_count) {
    throw std::invalid_argument("2D Hilbert index is outside its order range");
  }

  u64 x = 0;
  u64 y = 0;
  u64 remainder = index;
  for (int level = 0; level < order; ++level) {
    const u64 scale = u64{1} << level;
    const int rx = static_cast<int>((remainder >> 1) & u64{1});
    const int ry = static_cast<int>((remainder ^ static_cast<u64>(rx)) & u64{1});
    rotateHilbert2D(scale, x, y, rx, ry);
    x += scale * static_cast<u64>(rx);
    y += scale * static_cast<u64>(ry);
    remainder >>= 2;
  }
  return Point<2>{x, y};
}

struct Rotation3D {
  std::array<int, 3> source{};
  int flip_mask = 0;
};

inline const std::array<Rotation3D, 48>& rotation3DTable() {
  static const std::array<Rotation3D, 48> table = [] {
    std::array<Rotation3D, 48> result{};
    constexpr int permutations[6][3] = {
        {0, 1, 2}, {0, 2, 1}, {1, 0, 2},
        {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    int entry = 0;
    for (const auto& permutation : permutations) {
      for (int flip_mask = 0; flip_mask < 8; ++flip_mask) {
        result[static_cast<std::size_t>(entry)].source = {
            permutation[0], permutation[1], permutation[2]};
        result[static_cast<std::size_t>(entry)].flip_mask = flip_mask;
        ++entry;
      }
    }
    return result;
  }();
  return table;
}

// The order-one octant path is the 3-bit binary-reflected Gray path. The
// rotation indices are the recursive Skilling-style orientation state used
// at every octal digit; the table is verified by exhaustive adjacency tests
// through order 7 and by carry-boundary checks through order 20.
inline const std::array<Point<3>, 8>& hilbert3DBaseCorners() {
  static const std::array<Point<3>, 8> corners = [] {
    std::array<Point<3>, 8> result{};
    for (int digit = 0; digit < 8; ++digit) {
      const int gray = digit ^ (digit >> 1);
      result[static_cast<std::size_t>(digit)] = Point<3>{
          static_cast<u64>(gray & 1),
          static_cast<u64>((gray >> 1) & 1),
          static_cast<u64>((gray >> 2) & 1)};
    }
    return result;
  }();
  return corners;
}

inline constexpr std::array<int, 8> kHilbert3DRotationIndices = {
    32, 8, 0, 13, 3, 14, 14, 37};

inline Point<3> applyRotation3D(const Rotation3D& rotation, u64 scale,
                                const Point<3>& point) {
  Point<3> result{};
  for (int output_axis = 0; output_axis < 3; ++output_axis) {
    const std::size_t source_axis =
        static_cast<std::size_t>(rotation.source[output_axis]);
    u64 value = point[source_axis];
    if (((rotation.flip_mask >> output_axis) & 1) != 0) {
      value = scale - 1 - value;
    }
    result[static_cast<std::size_t>(output_axis)] = value;
  }
  return result;
}

inline int inverseGray3(int gray) noexcept {
  return gray ^ (gray >> 1) ^ (gray >> 2);
}

inline u64 hilbert3DEncode(int order, Point<3> coordinate) {
  validateOrder(3, order);
  const u64 side = gridSide(order);
  for (std::size_t axis = 0; axis < 3; ++axis) {
    if (coordinate[axis] >= side) {
      throw std::invalid_argument("3D Hilbert coordinate is outside its order grid");
    }
  }

  const auto& corners = hilbert3DBaseCorners();
  const auto& rotations = rotation3DTable();
  u64 index = 0;

  for (int level = order - 1; level >= 0; --level) {
    const u64 scale = u64{1} << level;
    int gray_corner = 0;
    for (int axis = 0; axis < 3; ++axis) {
      const int bit = static_cast<int>((coordinate[static_cast<std::size_t>(axis)] >>
                                        static_cast<unsigned>(level)) &
                                       u64{1});
      gray_corner |= bit << axis;
    }

    const int digit = inverseGray3(gray_corner);
    index |= static_cast<u64>(digit) << (3 * level);

    Point<3> residual{};
    const Point<3>& corner = corners[static_cast<std::size_t>(digit)];
    for (std::size_t axis = 0; axis < 3; ++axis) {
      residual[axis] = coordinate[axis] - scale * corner[axis];
    }

    const Rotation3D& rotation =
        rotations[static_cast<std::size_t>(kHilbert3DRotationIndices[static_cast<std::size_t>(digit)])];
    std::array<int, 3> inverse_source{};
    for (int output_axis = 0; output_axis < 3; ++output_axis) {
      inverse_source[rotation.source[output_axis]] = output_axis;
    }

    Point<3> lower_coordinates{};
    for (int source_axis = 0; source_axis < 3; ++source_axis) {
      const int output_axis = inverse_source[source_axis];
      u64 value = residual[static_cast<std::size_t>(output_axis)];
      if (((rotation.flip_mask >> output_axis) & 1) != 0) {
        value = scale - 1 - value;
      }
      lower_coordinates[static_cast<std::size_t>(source_axis)] = value;
    }
    coordinate = lower_coordinates;
  }
  return index;
}

inline u64 hilbert3DEncode(int order, u64 x, u64 y, u64 z) {
  return hilbert3DEncode(order, Point<3>{x, y, z});
}

inline Point<3> hilbert3DDecode(int order, u64 index) {
  validateOrder(3, order);
  const u64 code_count = u64{1} << (3 * order);
  if (index >= code_count) {
    throw std::invalid_argument("3D Hilbert index is outside its order range");
  }

  const auto& corners = hilbert3DBaseCorners();
  const auto& rotations = rotation3DTable();
  Point<3> coordinate{};

  for (int level = 0; level < order; ++level) {
    const u64 digit = (index >> static_cast<unsigned>(3 * level)) & u64{7};
    const int digit_value = static_cast<int>(digit);
    const u64 scale = u64{1} << level;
    const Rotation3D& rotation =
        rotations[static_cast<std::size_t>(
            kHilbert3DRotationIndices[static_cast<std::size_t>(digit_value)])];
    coordinate = applyRotation3D(rotation, scale, coordinate);
    const Point<3>& corner = corners[static_cast<std::size_t>(digit_value)];
    for (std::size_t axis = 0; axis < 3; ++axis) {
      coordinate[axis] += scale * corner[axis];
    }
  }
  return coordinate;
}

template <std::size_t Dim>
inline u64 mortonEncode(int order, const Point<Dim>& coordinate) {
  validateOrder(Dim, order);
  const u64 side = gridSide(order);
  for (std::size_t axis = 0; axis < Dim; ++axis) {
    if (coordinate[axis] >= side) {
      throw std::invalid_argument("Morton coordinate is outside its order grid");
    }
  }

  u64 index = 0;
  for (int bit = 0; bit < order; ++bit) {
    for (std::size_t axis = 0; axis < Dim; ++axis) {
      const u64 bit_value =
          (coordinate[axis] >> static_cast<unsigned>(bit)) & u64{1};
      const unsigned shift =
          static_cast<unsigned>(Dim * static_cast<std::size_t>(bit) + axis);
      index |= bit_value << shift;
    }
  }
  return index;
}

template <std::size_t Dim>
inline Point<Dim> mortonDecode(int order, u64 index) {
  validateOrder(Dim, order);
  const u64 code_count =
      u64{1} << static_cast<unsigned>(Dim * static_cast<std::size_t>(order));
  if (index >= code_count) {
    throw std::invalid_argument("Morton index is outside its order range");
  }

  Point<Dim> coordinate{};
  for (int bit = 0; bit < order; ++bit) {
    for (std::size_t axis = 0; axis < Dim; ++axis) {
      const unsigned shift =
          static_cast<unsigned>(Dim * static_cast<std::size_t>(bit) + axis);
      const u64 bit_value = (index >> shift) & u64{1};
      coordinate[axis] |= bit_value << static_cast<unsigned>(bit);
    }
  }
  return coordinate;
}

template <std::size_t Dim>
inline u64 encodeCurve(CurveKind kind, int order, const Point<Dim>& coordinate) {
  if constexpr (Dim == 2) {
    if (kind == CurveKind::Hilbert) {
      return hilbert2DEncode(order, coordinate[0], coordinate[1]);
    }
    return mortonEncode<2>(order, coordinate);
  } else if constexpr (Dim == 3) {
    if (kind == CurveKind::Hilbert) {
      return hilbert3DEncode(order, coordinate);
    }
    return mortonEncode<3>(order, coordinate);
  } else {
    throw std::invalid_argument("only 2D and 3D curves are supported");
  }
}

template <std::size_t Dim>
inline Point<Dim> decodeCurve(CurveKind kind, int order, u64 index) {
  if constexpr (Dim == 2) {
    if (kind == CurveKind::Hilbert) {
      return hilbert2DDecode(order, index);
    }
    return mortonDecode<2>(order, index);
  } else if constexpr (Dim == 3) {
    if (kind == CurveKind::Hilbert) {
      return hilbert3DDecode(order, index);
    }
    return mortonDecode<3>(order, index);
  } else {
    throw std::invalid_argument("only 2D and 3D curves are supported");
  }
}

template <std::size_t Dim>
inline bool clipSignedBox(const QueryBox<Dim>& query, int order, Box<Dim>& clipped) {
  validateOrder(Dim, order);
  const i64 maximum_coordinate = static_cast<i64>(gridSide(order) - 1);
  for (std::size_t axis = 0; axis < Dim; ++axis) {
    const i64 lower = std::max(query.min[axis], i64{0});
    const i64 upper = std::min(query.max[axis], maximum_coordinate);
    if (lower > upper) {
      return false;
    }
    clipped.min[axis] = static_cast<u64>(lower);
    clipped.max[axis] = static_cast<u64>(upper);
  }
  return true;
}

template <std::size_t Dim>
inline bool clipGridBox(const Box<Dim>& box, int order, Box<Dim>& clipped) {
  validateOrder(Dim, order);
  const u64 limit = gridSide(order) - 1;
  for (std::size_t axis = 0; axis < Dim; ++axis) {
    if (box.min[axis] > limit) {
      return false;
    }
    clipped.min[axis] = box.min[axis];
    clipped.max[axis] = std::min(box.max[axis], limit);
    if (clipped.max[axis] < clipped.min[axis]) {
      return false;
    }
  }
  return true;
}

struct DecomposeOptions {
  int max_depth = -1;
  u64 min_cell_side = 1;
};

struct PlanOptions : DecomposeOptions {
  std::size_t max_ranges = kDefaultMaxRanges;
};

struct PlanResult {
  std::vector<Range> ranges;
  std::vector<Range> decomposed;
  std::size_t initial_count = 0;
  std::size_t requested_max_ranges = 0;
  std::size_t merge_operations = 0;
  bool budget_satisfied = false;
};

template <std::size_t Dim>
struct Cell {
  Point<Dim> origin{};
  u64 side = 1;
  int depth = 0;
};

template <std::size_t Dim>
inline bool cellContainsBox(const Cell<Dim>& cell, const Box<Dim>& box) noexcept {
  for (std::size_t axis = 0; axis < Dim; ++axis) {
    const u64 end = cell.origin[axis] + cell.side - 1;
    if (cell.origin[axis] < box.min[axis] || end > box.max[axis]) {
      return false;
    }
  }
  return true;
}

template <std::size_t Dim>
inline bool cellIntersectsBox(const Cell<Dim>& cell, const Box<Dim>& box) noexcept {
  for (std::size_t axis = 0; axis < Dim; ++axis) {
    const u64 end = cell.origin[axis] + cell.side - 1;
    if (cell.origin[axis] > box.max[axis] || end < box.min[axis]) {
      return false;
    }
  }
  return true;
}

template <std::size_t Dim>
inline Range cellCodeRange(const Cell<Dim>& cell, int order, CurveKind kind) {
  const int remaining_bits = order - cell.depth;
  const u64 code_span =
      u64{1} << static_cast<unsigned>(Dim * static_cast<std::size_t>(remaining_bits));
  const u64 encoded = encodeCurve<Dim>(kind, order, cell.origin);
  const u64 low = encoded & ~(code_span - 1);
  return Range{low, low + code_span - 1};
}

template <std::size_t Dim>
inline void decomposeCell(const Cell<Dim>& cell, const Box<Dim>& box, int order,
                          CurveKind kind, int max_depth, u64 min_cell_side,
                          std::vector<Range>& output) {
  if (!cellIntersectsBox(cell, box)) {
    return;
  }
  if (cellContainsBox(cell, box)) {
    output.push_back(cellCodeRange(cell, order, kind));
    return;
  }
  if (cell.depth >= max_depth || cell.side <= min_cell_side) {
    output.push_back(cellCodeRange(cell, order, kind));
    return;
  }

  const u64 half = cell.side / 2;
  if (half == 0) {
    output.push_back(cellCodeRange(cell, order, kind));
    return;
  }

  Cell<Dim> child;
  child.side = half;
  child.depth = cell.depth + 1;
  const int child_count = 1 << static_cast<int>(Dim);
  for (int mask = 0; mask < child_count; ++mask) {
    for (std::size_t axis = 0; axis < Dim; ++axis) {
      const bool upper_half =
          ((mask >> static_cast<int>(axis)) & 1) != 0;
      child.origin[axis] = cell.origin[axis] + (upper_half ? half : 0);
    }
    decomposeCell(child, box, order, kind, max_depth, min_cell_side, output);
  }
}

template <std::size_t Dim>
inline std::vector<Range> decomposeBox(const Box<Dim>& box, int order,
                                       CurveKind kind = CurveKind::Hilbert,
                                       const DecomposeOptions& options = DecomposeOptions{}) {
  validateOrder(Dim, order);
  if (options.min_cell_side == 0) {
    throw std::invalid_argument("min_cell_side must be positive");
  }

  const int requested_depth = options.max_depth < 0 ? order : options.max_depth;
  const int max_depth = std::min(order, requested_depth);

  Cell<Dim> root;
  root.side = gridSide(order);
  std::vector<Range> raw;
  decomposeCell<Dim>(root, box, order, kind, max_depth, options.min_cell_side, raw);
  return coalesceRanges(std::move(raw));
}

template <std::size_t Dim>
inline PlanResult planBox(const Box<Dim>& box, int order,
                          CurveKind kind = CurveKind::Hilbert,
                          const PlanOptions& options = PlanOptions{}) {
  if (options.max_ranges == 0) {
    throw std::invalid_argument("max_ranges must be at least one");
  }

  PlanResult result;
  result.requested_max_ranges = options.max_ranges;
  const DecomposeOptions decomposition_options{options.max_depth,
                                              options.min_cell_side};
  result.decomposed =
      decomposeBox<Dim>(box, order, kind, decomposition_options);
  result.initial_count = result.decomposed.size();
  result.ranges = mergeRangesByGap(result.decomposed, options.max_ranges);
  result.merge_operations = result.initial_count - result.ranges.size();
  result.budget_satisfied = result.ranges.size() <= options.max_ranges;
  return result;
}

template <std::size_t Dim>
inline PlanResult planQueryBox(const QueryBox<Dim>& query, int order,
                                CurveKind kind = CurveKind::Hilbert,
                                const PlanOptions& options = PlanOptions{}) {
  Box<Dim> box;
  if (!clipSignedBox(query, order, box)) {
    PlanResult empty;
    empty.requested_max_ranges = options.max_ranges;
    empty.budget_satisfied = true;
    return empty;
  }
  return planBox<Dim>(box, order, kind, options);
}

inline u64 saturatingAddU64(u64 left, u64 right) noexcept {
  if (left > std::numeric_limits<u64>::max() - right) {
    return std::numeric_limits<u64>::max();
  }
  return left + right;
}

inline u64 squareSaturating(u64 value) noexcept {
  if (value >= (u64{1} << 32)) {
    return std::numeric_limits<u64>::max();
  }
  return value * value;
}

template <std::size_t Dim, class Value = std::string>
class SpatialKeyValueStore {
public:
  struct Record {
    Point<Dim> coordinate{};
    Value value{};
  };

  SpatialKeyValueStore(int order, CurveKind curve = CurveKind::Hilbert)
      : order_(order), curve_(curve) {
    validateOrder(Dim, order);
  }

  void put(const Point<Dim>& coordinate, Value value) {
    const u64 key = encodeCurve<Dim>(curve_, order_, coordinate);
    Record record{coordinate, std::move(value)};
    records_.insert_or_assign(key, std::move(record));
  }

  const Value* get(const Point<Dim>& coordinate) const {
    const u64 key = encodeCurve<Dim>(curve_, order_, coordinate);
    const auto iterator = records_.find(key);
    if (iterator == records_.end()) {
      return nullptr;
    }
    return &iterator->second.value;
  }

  bool erase(const Point<Dim>& coordinate) {
    const u64 key = encodeCurve<Dim>(curve_, order_, coordinate);
    return records_.erase(key) != 0;
  }

  std::size_t size() const noexcept {
    return records_.size();
  }

  const std::map<u64, Record>& records() const noexcept {
    return records_;
  }

  std::vector<Record> scanRange(const Range& range) const {
    std::vector<Record> result;
    const auto first = records_.lower_bound(range.lo);
    const auto last = records_.upper_bound(range.hi);
    for (auto iterator = first; iterator != last; ++iterator) {
      result.push_back(iterator->second);
    }
    return result;
  }

  std::vector<Record> queryBox(const QueryBox<Dim>& query,
                               const PlanOptions& options = PlanOptions{}) const {
    Box<Dim> box;
    if (!clipSignedBox(query, order_, box)) {
      return {};
    }
    return queryClippedBox(box, options);
  }

  std::vector<Record> queryGridBox(const Box<Dim>& box,
                                   const PlanOptions& options = PlanOptions{}) const {
    Box<Dim> clipped;
    if (!clipGridBox(box, order_, clipped)) {
      return {};
    }
    return queryClippedBox(clipped, options);
  }

  std::vector<Record> queryCircle(const CircleQuery<Dim>& circle,
                                  const PlanOptions& options = PlanOptions{}) const {
    Box<Dim> bounding_box;
    for (std::size_t axis = 0; axis < Dim; ++axis) {
      bounding_box.min[axis] =
          circle.center[axis] >= circle.radius
              ? circle.center[axis] - circle.radius
              : 0;
      bounding_box.max[axis] =
          saturatingAddU64(circle.center[axis], circle.radius);
    }

    Box<Dim> clipped;
    if (!clipGridBox(bounding_box, order_, clipped)) {
      return {};
    }

    const PlanResult plan = planBox<Dim>(clipped, order_, curve_, options);
    std::vector<Record> result;
    for (const Range& range : plan.ranges) {
      for (const Record& record : scanRange(range)) {
        if (matchesBox(record.coordinate, clipped) &&
            matchesCircle(record.coordinate, circle)) {
          result.push_back(record);
        }
      }
    }
    return result;
  }

private:
  int order_;
  CurveKind curve_;
  std::map<u64, Record> records_;

  std::vector<Record> queryClippedBox(const Box<Dim>& box,
                                      const PlanOptions& options) const {
    const PlanResult plan = planBox<Dim>(box, order_, curve_, options);
    std::vector<Record> result;
    for (const Range& range : plan.ranges) {
      for (const Record& record : scanRange(range)) {
        if (matchesBox(record.coordinate, box)) {
          result.push_back(record);
        }
      }
    }
    return result;
  }

  static bool matchesBox(const Point<Dim>& coordinate, const Box<Dim>& box) noexcept {
    for (std::size_t axis = 0; axis < Dim; ++axis) {
      if (coordinate[axis] < box.min[axis] || coordinate[axis] > box.max[axis]) {
        return false;
      }
    }
    return true;
  }

  static bool matchesCircle(const Point<Dim>& coordinate,
                            const CircleQuery<Dim>& circle) noexcept {
    u64 distance_squared = 0;
    for (std::size_t axis = 0; axis < Dim; ++axis) {
      const u64 difference =
          coordinate[axis] >= circle.center[axis]
              ? coordinate[axis] - circle.center[axis]
              : circle.center[axis] - coordinate[axis];
      const u64 term = squareSaturating(difference);
      const u64 maximum = std::numeric_limits<u64>::max();
      if (distance_squared > maximum - term) {
        distance_squared = maximum;
      } else {
        distance_squared += term;
      }
    }
    return distance_squared <= squareSaturating(circle.radius);
  }
};

}  // namespace spatial_hilbert

#endif  // SPATIAL_HILBERT_SPATIAL_HILBERT_HPP
