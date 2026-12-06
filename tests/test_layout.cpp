#include "dht/layout.hpp"

#include <cstdint>
#include <limits>
#include <set>

#include "dht/hash.hpp"
#include "test_util.hpp"

using namespace dht;

namespace {

void expect_healthy_full_ring(std::size_t bricks, std::uint64_t gen) {
  Layout layout = make_layout(bricks, gen);
  DHT_REQUIRE_EQ(layout.size(), bricks);
  DHT_REQUIRE_EQ(layout.gen, gen);
  LayoutReport report = validate_layout(layout, bricks);
  DHT_REQUIRE(report.healthy());

  DHT_REQUIRE_EQ(layout.intervals.front().start, 0U);
  DHT_REQUIRE_EQ(layout.intervals.back().stop, 0U);

  // No overlapping bricks and total coverage of exactly 2^32 hash values.
  std::set<SubvolId> owners;
  std::uint64_t covered = 0ULL;
  for (const LayoutInterval& interval : layout.intervals) {
    DHT_REQUIRE(owners.insert(interval.subvol).second);
    const std::uint64_t end =
        interval.stop == 0U
            ? static_cast<std::uint64_t>(
                  std::numeric_limits<std::uint32_t>::max()) +
                  1ULL
            : static_cast<std::uint64_t>(interval.stop);
    covered += end - static_cast<std::uint64_t>(interval.start);
  }
  DHT_REQUIRE_EQ(
      covered,
      static_cast<std::uint64_t>(
          std::numeric_limits<std::uint32_t>::max()) +
          1ULL);

  // Every hash of a deterministic name family routes to a valid brick.
  for (int index = 0; index < 500; ++index) {
    const std::uint32_t hash =
        hash_name("name-" + std::to_string(index));
    const SubvolId owner = route_hash(layout, hash);
    DHT_REQUIRE(owner != kInvalidSubvol);
    DHT_REQUIRE(static_cast<std::size_t>(owner) < bricks);
  }
  DHT_REQUIRE(route_hash(layout, 0U) == layout.intervals.front().subvol);
  DHT_REQUIRE(route_hash(layout, 0xFFFFFFFFU) ==
              layout.intervals.back().subvol);
}

}  // namespace

DHT_TEST(layout_balanced_full_ring_for_every_size) {
  for (std::size_t bricks = 1U; bricks <= 12U; ++bricks) {
    expect_healthy_full_ring(bricks, static_cast<std::uint64_t>(bricks));
  }
}

DHT_TEST(layout_detects_hole) {
  Layout layout;
  layout.gen = 2U;
  layout.intervals = {
      {0U, 0x00000000U, 0x40000000U},
      {1U, 0x50000000U, 0U},  // gap [0x40000000, 0x50000000)
  };
  LayoutReport report = validate_layout(layout, 2U);
  DHT_REQUIRE(has_anomaly(report.anomalies, Anomaly::kHole));
  DHT_REQUIRE(!report.healthy());
}

DHT_TEST(layout_detects_overlap) {
  Layout layout;
  layout.gen = 3U;
  layout.intervals = {
      {0U, 0x00000000U, 0x60000000U},
      {1U, 0x50000000U, 0U},  // overlaps [0x50000000, 0x60000000)
  };
  LayoutReport report = validate_layout(layout, 2U);
  DHT_REQUIRE(has_anomaly(report.anomalies, Anomaly::kOverlap));
}

DHT_TEST(layout_detects_boundary_and_generation) {
  Layout truncated;
  truncated.gen = 1U;
  truncated.intervals = {{0U, 0x10000000U, 0U}};
  LayoutReport boundary = validate_layout(truncated, 1U);
  DHT_REQUIRE(has_anomaly(boundary.anomalies, Anomaly::kBoundary));

  Layout mismatch = make_layout(3U, 1U);
  LayoutReport generation = validate_layout(mismatch, 4U);
  DHT_REQUIRE(
      has_anomaly(generation.anomalies, Anomaly::kGenerationMismatch));

  Layout unknown = make_layout(2U, 1U);
  unknown.intervals[1].subvol = 9U;
  LayoutReport bad_owner = validate_layout(unknown, 2U);
  DHT_REQUIRE(
      has_anomaly(bad_owner.anomalies, Anomaly::kUnknownSubvol));
}

DHT_TEST(layout_heal_rebuilds_full_ring_preserving_generation) {
  Layout broken;
  broken.gen = 7U;
  broken.intervals = {{0U, 0U, 0x33333333U}, {1U, 0x44444444U, 0U}};
  DHT_REQUIRE(!validate_layout(broken, 2U).healthy());

  Layout healed = heal_layout(broken, 2U);
  DHT_REQUIRE(validate_layout(healed, 2U).healthy());
  DHT_REQUIRE_EQ(healed.gen, 7U);
}

DHT_TEST(layout_scale_out_and_back_in_stays_hole_free) {
  for (std::size_t bricks = 1U; bricks <= 8U; ++bricks) {
    Layout grown = make_layout(bricks + 1U, 100U + bricks);
    DHT_REQUIRE(validate_layout(grown, bricks + 1U).healthy());
    Layout shrunk = make_layout(bricks, 200U + bricks);
    DHT_REQUIRE(validate_layout(shrunk, bricks).healthy());
  }
}

DHT_TEST_MAIN()
