#ifndef DHT_LAYOUT_HPP
#define DHT_LAYOUT_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace dht {

using SubvolId = std::uint32_t;

inline constexpr SubvolId kInvalidSubvol = static_cast<SubvolId>(-1);

// One half-open hash interval [start, stop) owned by a brick.
// A stop value of 0 is the ring sentinel meaning "through 0xFFFFFFFF", so the
// last interval of a complete layout always has stop == 0.
struct LayoutInterval {
  SubvolId subvol = kInvalidSubvol;
  std::uint32_t start = 0U;
  std::uint32_t stop = 0U;
};

// A directory DHT layout as carried by trusted.glusterfs.dht xattrs. Every
// participating brick contributes exactly one interval; gen is the layout
// generation (incremented on every fix-layout / add-brick / remove-brick).
struct Layout {
  std::uint64_t gen = 0U;
  std::vector<LayoutInterval> intervals;

  std::size_t size() const noexcept { return intervals.size(); }
  bool empty() const noexcept { return intervals.empty(); }
};

enum class Anomaly : unsigned {
  kNone = 0U,
  // A hash value is not covered by any interval.
  kHole = 1U << 0U,
  // Two intervals claim the same hash value.
  kOverlap = 1U << 1U,
  // First interval does not start at 0 / last does not end at the ring edge.
  kBoundary = 1U << 2U,
  // An interval references a brick that is not part of the volume.
  kUnknownSubvol = 1U << 3U,
  // The number of intervals differs from the number of bricks.
  kGenerationMismatch = 1U << 4U,
};

inline Anomaly operator|(Anomaly lhs, Anomaly rhs) noexcept {
  return static_cast<Anomaly>(static_cast<unsigned>(lhs) |
                              static_cast<unsigned>(rhs));
}

inline Anomaly operator&(Anomaly lhs, Anomaly rhs) noexcept {
  return static_cast<Anomaly>(static_cast<unsigned>(lhs) &
                              static_cast<unsigned>(rhs));
}

inline Anomaly& operator|=(Anomaly& lhs, Anomaly rhs) noexcept {
  lhs = lhs | rhs;
  return lhs;
}

inline bool has_anomaly(Anomaly set, Anomaly flag) noexcept {
  return (set & flag) != Anomaly::kNone;
}

struct LayoutReport {
  Anomaly anomalies = Anomaly::kNone;
  // Human readable descriptions, one per detected problem.
  std::vector<std::string> issues;

  bool healthy() const noexcept {
    return anomalies == Anomaly::kNone && issues.empty();
  }
};

// Build a balanced full-ring layout for brick_count subvolumes. Boundaries
// are distributed as evenly as possible; the final interval always wraps to
// the ring sentinel (stop == 0). Returns an empty layout for zero bricks.
Layout make_layout(std::size_t brick_count, std::uint64_t gen);

// Validate that the layout covers [0, 0xFFFFFFFF] exactly once per hash
// value, using only bricks in [0, expected_brick_count).
LayoutReport validate_layout(const Layout& layout,
                             std::size_t expected_brick_count);

// Rebuild a healthy full-ring layout for the given bricks, preserving the
// generation counter (caller bumps it for a real fix-layout operation).
Layout heal_layout(const Layout& broken, std::size_t brick_count);

// Resolve the owning brick of a hash value. Returns kInvalidSubvol when the
// layout does not cover the value (i.e. it contains a hole).
SubvolId route_hash(const Layout& layout, std::uint32_t hash) noexcept;

// Debug rendering, e.g. "[gen=3] b0[0x00000000-0x55555555) ...".
std::string describe_layout(const Layout& layout);

}  // namespace dht

#endif  // DHT_LAYOUT_HPP
