#include "dht/layout.hpp"

#include <iomanip>
#include <limits>
#include <sstream>

namespace dht {
namespace {

std::string hex32(std::uint32_t value) {
  std::ostringstream out;
  out << "0x" << std::hex << std::setw(8) << std::setfill('0') << value;
  return out.str();
}

}  // namespace

Layout make_layout(std::size_t brick_count, std::uint64_t gen) {
  Layout layout;
  layout.gen = gen;
  if (brick_count == 0U) {
    return layout;
  }
  layout.intervals.reserve(brick_count);

  constexpr std::uint64_t kRingSize =
      static_cast<std::uint64_t>(
          std::numeric_limits<std::uint32_t>::max()) +
      1ULL;  // 2^32
  const std::uint64_t base = kRingSize / brick_count;
  std::uint64_t remainder = kRingSize % brick_count;

  std::uint64_t cursor = 0ULL;
  for (std::size_t index = 0U; index < brick_count; ++index) {
    LayoutInterval interval;
    interval.subvol = static_cast<SubvolId>(index);
    interval.start = static_cast<std::uint32_t>(cursor);
    cursor += base + (remainder > 0ULL ? 1ULL : 0ULL);
    if (remainder > 0ULL) {
      --remainder;
    }
    if (index + 1U == brick_count) {
      interval.stop = 0U;  // ring sentinel
    } else {
      interval.stop = static_cast<std::uint32_t>(cursor);
    }
    layout.intervals.push_back(interval);
  }
  return layout;
}

LayoutReport validate_layout(const Layout& layout,
                             std::size_t expected_brick_count) {
  LayoutReport report;
  const auto flag = [&report](Anomaly anomaly, std::string message) {
    report.anomalies |= anomaly;
    report.issues.push_back(std::move(message));
  };

  if (layout.intervals.empty()) {
    flag(Anomaly::kGenerationMismatch, "layout has no intervals");
    return report;
  }
  if (layout.intervals.size() != expected_brick_count) {
    std::ostringstream message;
    message << "generation mismatch: " << layout.intervals.size()
            << " intervals but volume has " << expected_brick_count
            << " bricks";
    flag(Anomaly::kGenerationMismatch, message.str());
  }

  if (layout.intervals.front().start != 0U) {
    flag(Anomaly::kBoundary,
         "first interval does not start at 0x00000000: " +
             hex32(layout.intervals.front().start));
  }
  if (layout.intervals.back().stop != 0U) {
    flag(Anomaly::kBoundary,
         "last interval does not reach ring edge (stop sentinel 0): " +
             hex32(layout.intervals.back().stop));
  }

  std::uint64_t expected = 0ULL;
  for (std::size_t index = 0U; index < layout.intervals.size(); ++index) {
    const LayoutInterval& interval = layout.intervals[index];

    if (interval.subvol == kInvalidSubvol ||
        static_cast<std::size_t>(interval.subvol) >= expected_brick_count) {
      std::ostringstream message;
      message << "interval " << index << " references unknown subvol "
              << interval.subvol;
      flag(Anomaly::kUnknownSubvol, message.str());
    }

    if (interval.start != static_cast<std::uint32_t>(expected)) {
      if (interval.start > static_cast<std::uint32_t>(expected)) {
        std::ostringstream message;
        message << "hole between " << hex32(static_cast<std::uint32_t>(
                                         expected))
                << " and " << hex32(interval.start);
        flag(Anomaly::kHole, message.str());
      } else {
        std::ostringstream message;
        message << "overlap at " << hex32(interval.start)
                << " (previous interval already covered through "
                << hex32(static_cast<std::uint32_t>(expected - 1ULL))
                << ")";
        flag(Anomaly::kOverlap, message.str());
      }
    }

    if (interval.stop == 0U) {
      if (index + 1U != layout.intervals.size()) {
        flag(Anomaly::kOverlap,
             "ring sentinel stop used before the final interval");
      }
      expected = static_cast<std::uint64_t>(
                     std::numeric_limits<std::uint32_t>::max()) +
                 1ULL;
    } else {
      if (interval.stop <= interval.start) {
        std::ostringstream message;
        message << "empty/backwards interval " << index << ": "
                << hex32(interval.start) << " -> " << hex32(interval.stop);
        flag(Anomaly::kHole, message.str());
      }
      expected = static_cast<std::uint64_t>(interval.stop);
    }
  }

  if (expected !=
      static_cast<std::uint64_t>(
          std::numeric_limits<std::uint32_t>::max()) +
          1ULL) {
    flag(Anomaly::kHole,
         "layout does not cover the full 32-bit ring, ends at " +
             hex32(static_cast<std::uint32_t>(expected - 1ULL)));
  }
  return report;
}

Layout heal_layout(const Layout& broken, std::size_t brick_count) {
  Layout repaired = make_layout(brick_count, broken.gen);
  return repaired;
}

SubvolId route_hash(const Layout& layout, std::uint32_t hash) noexcept {
  for (const LayoutInterval& interval : layout.intervals) {
    if (hash >= interval.start &&
        (interval.stop == 0U || hash < interval.stop)) {
      return interval.subvol;
    }
  }
  return kInvalidSubvol;
}

std::string describe_layout(const Layout& layout) {
  std::ostringstream out;
  out << "[gen=" << layout.gen << "]";
  for (const LayoutInterval& interval : layout.intervals) {
    out << " b" << interval.subvol << "[" << hex32(interval.start) << "-";
    if (interval.stop == 0U) {
      out << "0xFFFFFFFF";
    } else {
      out << hex32(interval.stop);
    }
    out << ")";
  }
  return out.str();
}

}  // namespace dht
