#pragma once

#include <cstdint>

namespace fgw {

// Monotonic virtual clock in integer nanoseconds.
//
// The core never reads the wall clock. A driver (the deterministic DES
// harness or a gateway adapter) advances the clock explicitly, so every
// simulation run is reproducible and embedders can map this onto
// std::chrono::steady_clock when used in production.
using Time = int64_t;

constexpr Time ns(Time value) { return value; }
constexpr Time us(Time value) { return value * 1000; }
constexpr Time ms(Time value) { return value * 1000 * 1000; }
constexpr Time seconds(Time value) { return value * 1000 * 1000 * 1000; }

} // namespace fgw
