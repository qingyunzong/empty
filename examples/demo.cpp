#include "spatial_hilbert/spatial_hilbert.hpp"

#include <iostream>
#include <string>

using namespace spatial_hilbert;

namespace {

void printRanges(const char* label, const std::vector<Range>& ranges) {
  std::cout << label << ':';
  for (const Range& range : ranges) {
    std::cout << " [" << range.lo << ", " << range.hi << ']';
  }
  std::cout << '\n';
}

}  // namespace

int main() {
  std::cout << libraryVersion() << '\n';

  constexpr int order = 8;
  const Point<2> sample{37, 91};
  const u64 hilbert_key = hilbert2DEncode(order, sample[0], sample[1]);
  const Point<2> decoded = hilbert2DDecode(order, hilbert_key);
  std::cout << "2D point (" << sample[0] << ", " << sample[1] << ") -> Hilbert "
            << hilbert_key << " -> (" << decoded[0] << ", " << decoded[1] << ")\n";

  const Point<3> sample3{11, 29, 47};
  const u64 hilbert_key3 = hilbert3DEncode(6, sample3);
  const Point<3> decoded3 = hilbert3DDecode(6, hilbert_key3);
  std::cout << "3D point (" << sample3[0] << ", " << sample3[1] << ", " << sample3[2]
            << ") -> Hilbert " << hilbert_key3 << " -> (" << decoded3[0] << ", "
            << decoded3[1] << ", " << decoded3[2] << ")\n";

  const Box<2> window{Point<2>{20, 20}, Point<2>{220, 180}};
  PlanOptions options;
  options.max_depth = 6;
  options.max_ranges = 4;

  const PlanResult hilbert_plan = planBox<2>(window, order, CurveKind::Hilbert, options);
  const PlanResult z_plan = planBox<2>(window, order, CurveKind::ZOrder, options);
  std::cout << "Hilbert decomposition fragments=" << hilbert_plan.initial_count
            << ", budget ranges=" << hilbert_plan.ranges.size() << '\n';
  std::cout << "Z-Order decomposition fragments=" << z_plan.initial_count
            << ", budget ranges=" << z_plan.ranges.size() << '\n';
  printRanges("Hilbert scan intervals", hilbert_plan.ranges);
  printRanges("Z-Order scan intervals", z_plan.ranges);

  SpatialKeyValueStore<2> store(order);
  for (u64 x = 0; x < 256; x += 16) {
    for (u64 y = 0; y < 256; y += 16) {
      store.put(Point<2>{x, y}, "cell-" + std::to_string(x) + "-" + std::to_string(y));
    }
  }

  QueryBox<2> query;
  query.min = {16, 16};
  query.max = {128, 128};
  const std::vector<SpatialKeyValueStore<2>::Record> rows =
      store.queryBox(query, options);
  std::cout << "Rectangle query returned " << rows.size() << " exact KV records\n";

  const CircleQuery<2> circle{Point<2>{64, 64}, 24};
  const std::vector<SpatialKeyValueStore<2>::Record> circle_rows =
      store.queryCircle(circle, options);
  std::cout << "Circle query returned " << circle_rows.size() << " exact KV records\n";

  return 0;
}
