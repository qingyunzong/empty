#include "spatial_hilbert/spatial_hilbert.hpp"

#include <exception>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace spatial_hilbert;

namespace {

int g_check_count = 0;
int g_failure_count = 0;

void reportFailure(const char* file, int line, const std::string& message) {
  ++g_failure_count;
  std::cerr << "[FAIL] " << file << ':' << line << ' ' << message << '\n';
}

#define SH_CHECK(condition)                                                                  \
  do {                                                                                        \
    ++g_check_count;                                                                          \
    if (!(condition)) {                                                                       \
      std::ostringstream sh_message;                                                          \
      sh_message << "check failed: " #condition;                                              \
      reportFailure(__FILE__, __LINE__, sh_message.str());                                    \
    }                                                                                         \
  } while (0)

#define SH_CHECK_THROWS(expression)                                                           \
  do {                                                                                        \
    ++g_check_count;                                                                          \
    bool sh_threw = false;                                                                    \
    try {                                                                                     \
      (void)(expression);                                                                    \
    } catch (const std::exception&) {                                                         \
      sh_threw = true;                                                                        \
    }                                                                                         \
    if (!sh_threw) {                                                                          \
      reportFailure(__FILE__, __LINE__, "expected exception: " #expression);                    \
    }                                                                                         \
  } while (0)

template <std::size_t Dim>
u64 manhattanDistance(const Point<Dim>& left, const Point<Dim>& right) {
  u64 result = 0;
  for (std::size_t axis = 0; axis < Dim; ++axis) {
    result += left[axis] >= right[axis] ? left[axis] - right[axis]
                                        : right[axis] - left[axis];
  }
  return result;
}

template <std::size_t Dim>
std::vector<Point<Dim>> boundaryPoints(int order) {
  std::vector<Point<Dim>> points;
  const u64 limit = gridSide(order) - 1;
  const u64 middle = limit / 2;

  const int corner_count = 1 << static_cast<int>(Dim);
  for (int mask = 0; mask < corner_count; ++mask) {
    Point<Dim> point{};
    for (std::size_t axis = 0; axis < Dim; ++axis) {
      point[axis] = ((mask >> static_cast<int>(axis)) & 1) != 0 ? limit : 0;
    }
    points.push_back(point);
  }

  Point<Dim> center{};
  for (std::size_t axis = 0; axis < Dim; ++axis) {
    center[axis] = middle;
  }
  points.push_back(center);

  for (std::size_t axis = 0; axis < Dim; ++axis) {
    Point<Dim> high_mid{};
    Point<Dim> low_mid{};
    for (std::size_t other = 0; other < Dim; ++other) {
      high_mid[other] = other == axis ? middle : limit;
      low_mid[other] = other == axis ? middle : 0;
    }
    points.push_back(high_mid);
    points.push_back(low_mid);
  }
  return points;
}

std::vector<u64> boundaryCodes(u64 code_count) {
  std::vector<u64> codes{0, 1, 2, 3, 4, 5, 6, 7};
  auto add_code = [&](u64 code) {
    if (code < code_count) {
      codes.push_back(code);
    }
  };
  add_code(code_count - 1);
  if (code_count >= 2) {
    add_code(code_count - 2);
  }
  if (code_count >= 3) {
    add_code(code_count - 3);
  }
  add_code(code_count / 2);
  add_code(code_count / 2 + 1);
  std::sort(codes.begin(), codes.end());
  codes.erase(std::unique(codes.begin(), codes.end()), codes.end());
  return codes;
}

Point<2> randomPoint2(int order, std::mt19937_64& rng) {
  const u64 mask = gridSide(order) - 1;
  return Point<2>{rng() & mask, rng() & mask};
}

Point<3> randomPoint3(int order, std::mt19937_64& rng) {
  const u64 mask = gridSide(order) - 1;
  return Point<3>{rng() & mask, rng() & mask, rng() & mask};
}

u64 randomCode(std::size_t dimension, int order, std::mt19937_64& rng) {
  const u64 code_count =
      u64{1} << static_cast<unsigned>(dimension * static_cast<std::size_t>(order));
  return rng() & (code_count - 1);
}

PlanOptions fullPrecisionOptions(std::size_t max_ranges) {
  PlanOptions options;
  options.max_depth = -1;
  options.min_cell_side = 1;
  options.max_ranges = max_ranges;
  return options;
}

bool rangeContains(const Range& range, u64 value) {
  return value >= range.lo && value <= range.hi;
}

void testHilbert2DCodecAndContinuity() {
  std::mt19937_64 rng(0x2D2D2D2D2D2D2D2DULL);

  const Point<2> expected_order_two[] = {
      {0, 0}, {1, 0}, {1, 1}, {0, 1},
      {0, 2}, {0, 3}, {1, 3}, {1, 2}};
  for (u64 index = 0; index < 8; ++index) {
    SH_CHECK(hilbert2DDecode(2, index) == expected_order_two[index]);
  }

  for (int order = 0; order <= kMaxOrder2D; ++order) {
    const u64 side = gridSide(order);
    const u64 code_count = u64{1} << (2 * order);

    if (order <= 10) {
      for (u64 index = 0; index < code_count; ++index) {
        const Point<2> coordinate = hilbert2DDecode(order, index);
        SH_CHECK(hilbert2DEncode(order, coordinate[0], coordinate[1]) == index);
        if (index + 1 < code_count) {
          const Point<2> next = hilbert2DDecode(order, index + 1);
          SH_CHECK(manhattanDistance(coordinate, next) == 1);
        }
      }

      if (order <= 8) {
        for (u64 x = 0; x < side; ++x) {
          for (u64 y = 0; y < side; ++y) {
            const u64 index = hilbert2DEncode(order, x, y);
            const Point<2> expected{x, y};
            SH_CHECK(hilbert2DDecode(order, index) == expected);
          }
        }
      }
    } else {
      for (const Point<2>& coordinate : boundaryPoints<2>(order)) {
        const u64 index = hilbert2DEncode(order, coordinate[0], coordinate[1]);
        SH_CHECK(hilbert2DDecode(order, index) == coordinate);
      }
      for (int sample = 0; sample < 256; ++sample) {
        const Point<2> coordinate = randomPoint2(order, rng);
        const u64 index = hilbert2DEncode(order, coordinate[0], coordinate[1]);
        SH_CHECK(hilbert2DDecode(order, index) == coordinate);
      }
      for (u64 index : boundaryCodes(code_count)) {
        const Point<2> coordinate = hilbert2DDecode(order, index);
        SH_CHECK(hilbert2DEncode(order, coordinate[0], coordinate[1]) == index);
      }
      for (int sample = 0; sample < 256; ++sample) {
        const u64 index = randomCode(2, order, rng);
        const Point<2> coordinate = hilbert2DDecode(order, index);
        SH_CHECK(hilbert2DEncode(order, coordinate[0], coordinate[1]) == index);
      }
      for (u64 index : boundaryCodes(code_count)) {
        if (index + 1 < code_count) {
          SH_CHECK(manhattanDistance(hilbert2DDecode(order, index),
                                     hilbert2DDecode(order, index + 1)) == 1);
        }
      }
      for (int sample = 0; sample < 20000; ++sample) {
        const u64 index = rng() % (code_count - 1);
        SH_CHECK(manhattanDistance(hilbert2DDecode(order, index),
                                   hilbert2DDecode(order, index + 1)) == 1);
      }
    }
  }

  // Every carry boundary at the maximum order is checked directly. Outer
  // orientation transforms are Manhattan isometries, so these stage checks
  // cover arbitrary higher prefixes as well.
  for (int level = 0; level < kMaxOrder2D; ++level) {
    const u64 block = u64{1} << (2 * level);
    for (int digit = 0; digit < 3; ++digit) {
      const u64 end = static_cast<u64>(digit) * block + (block - 1);
      const u64 start_next = static_cast<u64>(digit + 1) * block;
      SH_CHECK(manhattanDistance(hilbert2DDecode(kMaxOrder2D, end),
                                 hilbert2DDecode(kMaxOrder2D, start_next)) == 1);
    }
  }

  SH_CHECK_THROWS(hilbert2DEncode(32, 0, 0));
  SH_CHECK_THROWS(hilbert2DEncode(31, u64{1} << 31, 0));
  SH_CHECK_THROWS(hilbert2DDecode(31, u64{1} << 62));
}

void testHilbert3DCodecAndContinuity() {
  std::mt19937_64 rng(0x3D3D3D3D3D3D3D3DULL);

  const Point<3> expected_order_one[] = {
      {0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0},
      {0, 1, 1}, {1, 1, 1}, {1, 0, 1}, {0, 0, 1}};
  for (u64 index = 0; index < 8; ++index) {
    SH_CHECK(hilbert3DDecode(1, index) == expected_order_one[index]);
  }

  for (int order = 0; order <= kMaxOrder3D; ++order) {
    const u64 code_count = u64{1} << (3 * order);

    if (order <= 7) {
      for (u64 index = 0; index < code_count; ++index) {
        const Point<3> coordinate = hilbert3DDecode(order, index);
        SH_CHECK(hilbert3DEncode(order, coordinate) == index);
        if (index + 1 < code_count) {
          const Point<3> next = hilbert3DDecode(order, index + 1);
          SH_CHECK(manhattanDistance(coordinate, next) == 1);
        }
      }

      if (order <= 5) {
        const u64 side = gridSide(order);
        for (u64 x = 0; x < side; ++x) {
          for (u64 y = 0; y < side; ++y) {
            for (u64 z = 0; z < side; ++z) {
              const Point<3> coordinate{x, y, z};
              const u64 index = hilbert3DEncode(order, coordinate);
              SH_CHECK(hilbert3DDecode(order, index) == coordinate);
            }
          }
        }
      }
    } else {
      for (const Point<3>& coordinate : boundaryPoints<3>(order)) {
        const u64 index = hilbert3DEncode(order, coordinate);
        SH_CHECK(hilbert3DDecode(order, index) == coordinate);
      }
      for (int sample = 0; sample < 256; ++sample) {
        const Point<3> coordinate = randomPoint3(order, rng);
        const u64 index = hilbert3DEncode(order, coordinate);
        SH_CHECK(hilbert3DDecode(order, index) == coordinate);
      }
      for (u64 index : boundaryCodes(code_count)) {
        const Point<3> coordinate = hilbert3DDecode(order, index);
        SH_CHECK(hilbert3DEncode(order, coordinate) == index);
      }
      for (int sample = 0; sample < 256; ++sample) {
        const u64 index = randomCode(3, order, rng);
        const Point<3> coordinate = hilbert3DDecode(order, index);
        SH_CHECK(hilbert3DEncode(order, coordinate) == index);
      }
      for (u64 index : boundaryCodes(code_count)) {
        if (index + 1 < code_count) {
          SH_CHECK(manhattanDistance(hilbert3DDecode(order, index),
                                     hilbert3DDecode(order, index + 1)) == 1);
        }
      }
      for (int sample = 0; sample < 5000; ++sample) {
        const u64 index = rng() % (code_count - 1);
        SH_CHECK(manhattanDistance(hilbert3DDecode(order, index),
                                   hilbert3DDecode(order, index + 1)) == 1);
      }
    }
  }

  for (int level = 0; level < kMaxOrder3D; ++level) {
    const u64 block = u64{1} << (3 * level);
    for (int digit = 0; digit < 7; ++digit) {
      const u64 end = static_cast<u64>(digit) * block + (block - 1);
      const u64 start_next = static_cast<u64>(digit + 1) * block;
      SH_CHECK(manhattanDistance(hilbert3DDecode(kMaxOrder3D, end),
                                 hilbert3DDecode(kMaxOrder3D, start_next)) == 1);
    }
  }

  SH_CHECK_THROWS(hilbert3DEncode(21, Point<3>{0, 0, 0}));
  SH_CHECK_THROWS(hilbert3DEncode(20, Point<3>{u64{1} << 20, 0, 0}));
  SH_CHECK_THROWS(hilbert3DDecode(20, u64{1} << 60));
}

void testMortonBaseline() {
  SH_CHECK(mortonEncode<2>(2, Point<2>{1, 0}) == 1);
  SH_CHECK(mortonEncode<2>(2, Point<2>{0, 1}) == 2);
  SH_CHECK(mortonEncode<2>(2, Point<2>{1, 1}) == 3);
  SH_CHECK(mortonEncode<2>(2, Point<2>{2, 0}) == 4);
  SH_CHECK(mortonEncode<2>(2, Point<2>{0, 2}) == 8);
  SH_CHECK(mortonEncode<3>(1, Point<3>{1, 0, 0}) == 1);
  SH_CHECK(mortonEncode<3>(1, Point<3>{0, 1, 0}) == 2);
  SH_CHECK(mortonEncode<3>(1, Point<3>{0, 0, 1}) == 4);

  std::mt19937_64 rng(0x4D4D4D4D4D4D4D4DULL);
  for (int order = 0; order <= 8; ++order) {
    const u64 side = gridSide(order);
    for (u64 x = 0; x < side; ++x) {
      for (u64 y = 0; y < side; ++y) {
        const Point<2> point{x, y};
        SH_CHECK(mortonDecode<2>(order, mortonEncode<2>(order, point)) == point);
      }
    }
  }
  for (int order = 0; order <= 6; ++order) {
    const u64 side = gridSide(order);
    for (u64 x = 0; x < side; ++x) {
      for (u64 y = 0; y < side; ++y) {
        for (u64 z = 0; z < side; ++z) {
          const Point<3> point{x, y, z};
          SH_CHECK(mortonDecode<3>(order, mortonEncode<3>(order, point)) == point);
        }
      }
    }
  }
  for (int sample = 0; sample < 1000; ++sample) {
    const Point<2> point = randomPoint2(kMaxOrder2D, rng);
    SH_CHECK(mortonDecode<2>(kMaxOrder2D, mortonEncode<2>(kMaxOrder2D, point)) ==
             point);
    const Point<3> three = randomPoint3(kMaxOrder3D, rng);
    SH_CHECK(mortonDecode<3>(kMaxOrder3D, mortonEncode<3>(kMaxOrder3D, three)) ==
             three);
  }
}

void testGreedyGapMerger() {
  const std::vector<Range> input{Range{0, 0}, Range{10, 10},
                                  Range{20, 20}, Range{100, 100}};

  const std::vector<Range> two = mergeRangesByGap(input, 2);
  SH_CHECK(two.size() == 2);
  SH_CHECK(two[0].lo == 0 && two[0].hi == 20);
  SH_CHECK(two[1].lo == 100 && two[1].hi == 100);

  const std::vector<Range> one = mergeRangesByGap(input, 1);
  SH_CHECK(one.size() == 1);
  SH_CHECK(one[0].lo == 0 && one[0].hi == 100);

  SH_CHECK_THROWS(mergeRangesByGap(input, 0));

  std::mt19937_64 rng(0x6A6A6A6A6A6A6A6AULL);
  for (int iteration = 0; iteration < 1000; ++iteration) {
    std::vector<Range> ranges;
    const std::size_t count = 1 + static_cast<std::size_t>(rng() % 40);
    for (std::size_t index = 0; index < count; ++index) {
      const u64 left = rng() % 1000;
      const u64 right = left + rng() % 100;
      ranges.push_back(Range{left, right});
    }
    const std::size_t budget = 1 + static_cast<std::size_t>(rng() % count);
    const std::vector<Range> merged = mergeRangesByGap(ranges, budget);
    SH_CHECK(merged.size() <= budget);
    for (const Range& original : ranges) {
      bool contained = false;
      for (const Range& result : merged) {
        if (result.lo <= original.lo && result.hi >= original.hi) {
          contained = true;
          break;
        }
      }
      SH_CHECK(contained);
    }
  }
}

template <std::size_t Dim>
void assertPlanCoversBox(const Box<Dim>& box, int order,
                          const PlanOptions& options) {
  const PlanResult plan = planBox<Dim>(box, order, CurveKind::Hilbert, options);
  SH_CHECK(plan.budget_satisfied);
  SH_CHECK(plan.ranges.size() <= options.max_ranges);
  SH_CHECK(plan.merge_operations + plan.ranges.size() == plan.initial_count ||
           plan.initial_count <= options.max_ranges);

  auto covered = [&](u64 index) {
    for (const Range& range : plan.ranges) {
      if (rangeContains(range, index)) {
        return true;
      }
    }
    return false;
  };

  if constexpr (Dim == 2) {
    for (u64 x = box.min[0]; x <= box.max[0]; ++x) {
      for (u64 y = box.min[1]; y <= box.max[1]; ++y) {
        const Point<2> point{x, y};
        SH_CHECK(covered(encodeCurve<2>(CurveKind::Hilbert, order, point)));
      }
    }
  } else if constexpr (Dim == 3) {
    for (u64 x = box.min[0]; x <= box.max[0]; ++x) {
      for (u64 y = box.min[1]; y <= box.max[1]; ++y) {
        for (u64 z = box.min[2]; z <= box.max[2]; ++z) {
          const Point<3> point{x, y, z};
          SH_CHECK(covered(encodeCurve<3>(CurveKind::Hilbert, order, point)));
        }
      }
    }
  }
}

template <std::size_t Dim>
Box<Dim> randomSmallBox(std::mt19937_64& rng, u64 coordinate_span) {
  Box<Dim> box;
  for (std::size_t axis = 0; axis < Dim; ++axis) {
    const u64 first = rng() % coordinate_span;
    const u64 length = rng() % 12;
    const u64 second = std::min(coordinate_span - 1, first + length);
    box.min[axis] = std::min(first, second);
    box.max[axis] = std::max(first, second);
  }
  return box;
}

void testPlannerCoverageAndBudget() {
  std::mt19937_64 rng(0x7B7B7B7B7B7B7B7BULL);

  const Box<2> boxes2[] = {
      Box<2>{{0, 0}, {255, 255}},
      Box<2>{{17, 0}, {17, 255}},
      Box<2>{{0, 33}, {255, 33}},
      Box<2>{{1, 1}, {254, 254}},
      Box<2>{{30, 40}, {90, 120}}};
  for (const Box<2>& box : boxes2) {
    for (std::size_t budget = 1; budget <= 8; budget += 1) {
      assertPlanCoversBox<2>(box, 8, fullPrecisionOptions(budget));
    }
  }
  for (int iteration = 0; iteration < 80; ++iteration) {
    const Box<2> box = randomSmallBox<2>(rng, 64);
    const std::size_t budget = 1 + static_cast<std::size_t>(rng() % 8);
    assertPlanCoversBox<2>(box, 8, fullPrecisionOptions(budget));

    PlanOptions shallow = fullPrecisionOptions(budget);
    shallow.max_depth = 2;
    assertPlanCoversBox<2>(box, 8, shallow);
  }

  const Box<3> boxes3[] = {
      Box<3>{{0, 0, 0}, {31, 31, 31}},
      Box<3>{{10, 0, 0}, {10, 31, 31}},
      Box<3>{{0, 12, 0}, {31, 12, 31}},
      Box<3>{{1, 1, 1}, {30, 30, 30}},
      Box<3>{{4, 5, 6}, {20, 22, 18}}};
  for (const Box<3>& box : boxes3) {
    for (std::size_t budget = 1; budget <= 6; budget += 1) {
      assertPlanCoversBox<3>(box, 5, fullPrecisionOptions(budget));
    }
  }
  for (int iteration = 0; iteration < 40; ++iteration) {
    const Box<3> box = randomSmallBox<3>(rng, 32);
    const std::size_t budget = 1 + static_cast<std::size_t>(rng() % 6);
    assertPlanCoversBox<3>(box, 5, fullPrecisionOptions(budget));
    PlanOptions shallow = fullPrecisionOptions(budget);
    shallow.max_depth = 2;
    assertPlanCoversBox<3>(box, 5, shallow);
  }

  SH_CHECK_THROWS(planBox<2>(Box<2>{}, 32, CurveKind::Hilbert, PlanOptions{}));
}

void testHilbertFewerFragmentsThanZOrder() {
  DecomposeOptions depth_options;
  depth_options.max_depth = 6;
  depth_options.min_cell_side = 1;

  const Box<2> boxes2[] = {
      Box<2>{{8, 8}, {240, 240}},
      Box<2>{{1, 1}, {254, 254}},
      Box<2>{{13, 29}, {200, 180}},
      Box<2>{{40, 80}, {220, 120}},
      Box<2>{{0, 0}, {255, 255}},
      Box<2>{{80, 80}, {170, 170}},
      Box<2>{{4, 120}, {120, 128}},
      Box<2>{{120, 4}, {128, 120}},
      Box<2>{{30, 30}, {220, 220}},
      Box<2>{{60, 10}, {190, 90}}};
  std::size_t hilbert_total_2d = 0;
  std::size_t z_total_2d = 0;
  for (const Box<2>& box : boxes2) {
    hilbert_total_2d += decomposeBox<2>(box, 8, CurveKind::Hilbert, depth_options).size();
    z_total_2d += decomposeBox<2>(box, 8, CurveKind::ZOrder, depth_options).size();
  }
  SH_CHECK(hilbert_total_2d < z_total_2d);

  DecomposeOptions depth_options_3d;
  depth_options_3d.max_depth = 4;
  const Box<3> boxes3[] = {
      Box<3>{{4, 4, 4}, {60, 60, 60}},
      Box<3>{{1, 1, 1}, {62, 62, 62}},
      Box<3>{{5, 9, 13}, {50, 45, 40}},
      Box<3>{{10, 20, 30}, {55, 40, 50}},
      Box<3>{{0, 0, 0}, {63, 63, 63}},
      Box<3>{{20, 20, 20}, {45, 45, 45}},
      Box<3>{{2, 30, 30}, {30, 34, 34}},
      Box<3>{{30, 2, 30}, {34, 30, 34}},
      Box<3>{{30, 30, 2}, {34, 34, 30}}};
  std::size_t hilbert_total_3d = 0;
  std::size_t z_total_3d = 0;
  for (const Box<3>& box : boxes3) {
    hilbert_total_3d += decomposeBox<3>(box, 6, CurveKind::Hilbert, depth_options_3d).size();
    z_total_3d += decomposeBox<3>(box, 6, CurveKind::ZOrder, depth_options_3d).size();
  }
  SH_CHECK(hilbert_total_3d < z_total_3d);
}

void testMaximumOrderPlannerSmoke() {
  {
    const int order = kMaxOrder2D;
    const u64 full_limit = gridSide(order) - 1;
    const Box<2> full{Point<2>{0, 0}, Point<2>{full_limit, full_limit}};
    const PlanResult full_plan = planBox<2>(full, order, CurveKind::Hilbert);
    SH_CHECK(full_plan.ranges.size() == 1);
    SH_CHECK(full_plan.ranges[0].lo == 0);
    SH_CHECK(full_plan.ranges[0].hi == (u64{1} << (2 * order)) - 1);

    std::mt19937_64 rng(0xE2E2E2E2E2E2E2E2ULL);
    for (int trial = 0; trial < 5; ++trial) {
      Box<2> box;
      const u64 coordinate_limit = (u64{1} << 30) - 1;
      for (std::size_t axis = 0; axis < 2; ++axis) {
        box.min[axis] = rng() % coordinate_limit;
        const u64 length = rng() % 100000;
        box.max[axis] = std::min(full_limit, box.min[axis] + length);
      }
      PlanOptions options;
      options.max_depth = 10;
      options.max_ranges = 4;
      const PlanResult plan = planBox<2>(box, order, CurveKind::Hilbert, options);
      SH_CHECK(plan.budget_satisfied);
      SH_CHECK(plan.ranges.size() <= 4);
      for (int sample = 0; sample < 200; ++sample) {
        Point<2> point;
        for (std::size_t axis = 0; axis < 2; ++axis) {
          point[axis] = box.min[axis] + rng() % (box.max[axis] - box.min[axis] + 1);
        }
        const u64 index = encodeCurve<2>(CurveKind::Hilbert, order, point);
        bool covered = false;
        for (const Range& range : plan.ranges) {
          covered = covered || rangeContains(range, index);
        }
        SH_CHECK(covered);
      }
    }
  }

  {
    const int order = kMaxOrder3D;
    const u64 full_limit = gridSide(order) - 1;
    const Box<3> full{Point<3>{0, 0, 0},
                      Point<3>{full_limit, full_limit, full_limit}};
    const PlanResult full_plan = planBox<3>(full, order, CurveKind::Hilbert);
    SH_CHECK(full_plan.ranges.size() == 1);
    SH_CHECK(full_plan.ranges[0].lo == 0);
    SH_CHECK(full_plan.ranges[0].hi == (u64{1} << (3 * order)) - 1);

    std::mt19937_64 rng(0xE3E3E3E3E3E3E3E3ULL);
    for (int trial = 0; trial < 5; ++trial) {
      Box<3> box;
      const u64 coordinate_limit = (u64{1} << 18) - 1;
      for (std::size_t axis = 0; axis < 3; ++axis) {
        box.min[axis] = rng() % coordinate_limit;
        const u64 length = rng() % 10000;
        box.max[axis] = std::min(full_limit, box.min[axis] + length);
      }
      PlanOptions options;
      options.max_depth = 7;
      options.max_ranges = 4;
      const PlanResult plan = planBox<3>(box, order, CurveKind::Hilbert, options);
      SH_CHECK(plan.budget_satisfied);
      SH_CHECK(plan.ranges.size() <= 4);
      for (int sample = 0; sample < 200; ++sample) {
        Point<3> point;
        for (std::size_t axis = 0; axis < 3; ++axis) {
          point[axis] = box.min[axis] + rng() % (box.max[axis] - box.min[axis] + 1);
        }
        const u64 index = encodeCurve<3>(CurveKind::Hilbert, order, point);
        bool covered = false;
        for (const Range& range : plan.ranges) {
          covered = covered || rangeContains(range, index);
        }
        SH_CHECK(covered);
      }
    }
  }
}

template <std::size_t Dim>
std::set<u64> bruteForceBoxKeys(const SpatialKeyValueStore<Dim, std::string>& store,
                                const QueryBox<Dim>& query, int order) {
  std::set<u64> expected;
  for (const auto& entry : store.records()) {
    const Point<Dim>& coordinate = entry.second.coordinate;
    bool inside = true;
    for (std::size_t axis = 0; axis < Dim; ++axis) {
      const i64 value = static_cast<i64>(coordinate[axis]);
      if (value < query.min[axis] || value > query.max[axis]) {
        inside = false;
        break;
      }
    }
    if (inside) {
      expected.insert(encodeCurve<Dim>(CurveKind::Hilbert, order, coordinate));
    }
  }
  return expected;
}

template <std::size_t Dim>
std::set<u64> resultKeys(const std::vector<typename SpatialKeyValueStore<Dim, std::string>::Record>& records,
                         int order, CurveKind kind) {
  std::set<u64> keys;
  for (const auto& record : records) {
    keys.insert(encodeCurve<Dim>(kind, order, record.coordinate));
  }
  return keys;
}

void testKeyValueStore2D() {
  constexpr int order = 6;
  SpatialKeyValueStore<2> store(order);
  for (u64 x = 0; x < gridSide(order); ++x) {
    for (u64 y = 0; y < gridSide(order); ++y) {
      store.put(Point<2>{x, y}, "value-" + std::to_string(x) + "-" + std::to_string(y));
    }
  }
  SH_CHECK(store.size() == 4096);
  const std::string* value = store.get(Point<2>{32, 32});
  SH_CHECK(value != nullptr && *value == "value-32-32");
  SH_CHECK(store.erase(Point<2>{32, 32}));
  SH_CHECK(store.get(Point<2>{32, 32}) == nullptr);
  store.put(Point<2>{32, 32}, "restored");
  SH_CHECK(*store.get(Point<2>{32, 32}) == "restored");

  const QueryBox<2> queries[] = {
      QueryBox<2>{{0, 0}, {63, 63}},
      QueryBox<2>{{10, 12}, {50, 55}},
      QueryBox<2>{{-5, -10}, {10, 20}},
      QueryBox<2>{{40, 40}, {70, 70}},
      QueryBox<2>{{31, 0}, {33, 63}},
      QueryBox<2>{{0, 31}, {63, 33}}};

  for (const QueryBox<2>& query : queries) {
    const std::set<u64> expected = bruteForceBoxKeys(store, query, order);
    for (std::size_t budget = 1; budget <= 8; budget += 1) {
      const PlanOptions options = fullPrecisionOptions(budget);
      const std::vector<SpatialKeyValueStore<2>::Record> result =
          store.queryBox(query, options);
      const std::set<u64> actual = resultKeys<2>(result, order, CurveKind::Hilbert);
      SH_CHECK(actual == expected);
      SH_CHECK(result.size() == expected.size());
    }
  }

  const CircleQuery<2> circle{Point<2>{32, 32}, 10};
  std::set<u64> expected_circle;
  for (const auto& entry : store.records()) {
    const Point<2>& point = entry.second.coordinate;
    u64 distance_squared = 0;
    for (std::size_t axis = 0; axis < 2; ++axis) {
      const u64 difference = point[axis] >= circle.center[axis]
                                 ? point[axis] - circle.center[axis]
                                 : circle.center[axis] - point[axis];
      distance_squared += squareSaturating(difference);
    }
    if (distance_squared <= squareSaturating(circle.radius)) {
      expected_circle.insert(entry.first);
    }
  }
  for (std::size_t budget = 1; budget <= 6; ++budget) {
    const PlanOptions options = fullPrecisionOptions(budget);
    const auto result = store.queryCircle(circle, options);
    const std::set<u64> actual = resultKeys<2>(result, order, CurveKind::Hilbert);
    SH_CHECK(actual == expected_circle);
  }
}

void testKeyValueStore3DAndZOrderStore() {
  constexpr int order = 5;
  SpatialKeyValueStore<3> store(order);
  for (u64 x = 0; x < gridSide(order); ++x) {
    for (u64 y = 0; y < gridSide(order); ++y) {
      for (u64 z = 0; z < gridSide(order); ++z) {
        store.put(Point<3>{x, y, z}, "v");
      }
    }
  }
  SH_CHECK(store.size() == 32768);

  const QueryBox<3> queries[] = {
      QueryBox<3>{{0, 0, 0}, {31, 31, 31}},
      QueryBox<3>{{4, 5, 6}, {20, 22, 18}},
      QueryBox<3>{{-2, 10, -3}, {8, 20, 12}},
      QueryBox<3>{{15, 0, 0}, {17, 31, 31}}};
  for (const QueryBox<3>& query : queries) {
    const std::set<u64> expected = bruteForceBoxKeys(store, query, order);
    for (std::size_t budget = 1; budget <= 5; ++budget) {
      const PlanOptions options = fullPrecisionOptions(budget);
      const auto result = store.queryBox(query, options);
      const std::set<u64> actual = resultKeys<3>(result, order, CurveKind::Hilbert);
      SH_CHECK(actual == expected);
    }
  }

  const CircleQuery<3> sphere{Point<3>{16, 16, 16}, 8};
  std::set<u64> expected_sphere;
  for (const auto& entry : store.records()) {
    u64 distance_squared = 0;
    for (std::size_t axis = 0; axis < 3; ++axis) {
      const u64 difference = entry.second.coordinate[axis] >= sphere.center[axis]
                                ? entry.second.coordinate[axis] - sphere.center[axis]
                                : sphere.center[axis] - entry.second.coordinate[axis];
      distance_squared += squareSaturating(difference);
    }
    if (distance_squared <= squareSaturating(sphere.radius)) {
      expected_sphere.insert(entry.first);
    }
  }
  const auto sphere_result = store.queryCircle(sphere, fullPrecisionOptions(4));
  SH_CHECK(resultKeys<3>(sphere_result, order, CurveKind::Hilbert) == expected_sphere);

  std::mt19937_64 rng(0x5A5A5A5A5A5A5A5AULL);
  SpatialKeyValueStore<2> zstore(8, CurveKind::ZOrder);
  std::set<u64> inserted_morton_keys;
  for (int sample = 0; sample < 1000; ++sample) {
    const Point<2> point = randomPoint2(8, rng);
    zstore.put(point, "z");
    inserted_morton_keys.insert(mortonEncode<2>(8, point));
  }
  SH_CHECK(zstore.size() == inserted_morton_keys.size());
  QueryBox<2> zquery;
  zquery.min = {10, 10};
  zquery.max = {200, 200};
  const auto zresult = zstore.queryBox(zquery, fullPrecisionOptions(4));
  std::set<u64> expected_z;
  for (const auto& entry : zstore.records()) {
    const Point<2>& p = entry.second.coordinate;
    if (p[0] >= 10 && p[0] <= 200 && p[1] >= 10 && p[1] <= 200) {
      expected_z.insert(entry.first);
    }
  }
  SH_CHECK(resultKeys<2>(zresult, 8, CurveKind::ZOrder) == expected_z);
}

}  // namespace

int main() {
  std::cout << "spatial_hilbert " << libraryVersion() << '\n';
  testHilbert2DCodecAndContinuity();
  testHilbert3DCodecAndContinuity();
  testMortonBaseline();
  testGreedyGapMerger();
  testPlannerCoverageAndBudget();
  testHilbertFewerFragmentsThanZOrder();
  testMaximumOrderPlannerSmoke();
  testKeyValueStore2D();
  testKeyValueStore3DAndZOrderStore();

  std::cout << "checks=" << g_check_count << " failures=" << g_failure_count << '\n';
  if (g_failure_count != 0) {
    return 1;
  }
  std::cout << "all spatial_hilbert tests passed\n";
  return 0;
}
