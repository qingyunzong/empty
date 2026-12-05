# FP8 Delayed Scaling Engine

A dependency-free C++17 runtime for OCP/OFP8 `E4M3` and `E5M2` software
codec, ring-buffer delayed scaling, rank-wide `amax` reduction, and
overflow/underflow alerts.

## Layout

- `include/fp8/fp8_codec.hpp` — public FP8 format and codec API.
- `include/fp8/delayed_scaling.hpp` — ring history, scale policy, manager,
  reduction interface, alert sink, and quantization pipeline.
- `include/fp8/fp8.hpp` — umbrella header.
- `src/fp8_codec.cpp` — exact f32 ↔ FP8 bit conversion and RNE rounding.
- `src/delayed_scaling.cpp` — delayed scaling and quantization implementation.
- `tests/test_fp8.cpp` — exhaustive byte-code and convergence tests.

## Build and test

```sh
cmake -S . -B build
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

The library and tests are compiled with
`-Wall -Wextra -Wconversion -Werror` under C++17.

## Codec semantics

- `E4M3`: bias `7`, 3 mantissa bits, finite maximum `448.0` (`0x7E`);
  `0x7F/0xFF` are the only NaN codes and there is no infinity code.
  Out-of-range finite values saturate to `0x7E/0xFE`.
- `E5M2`: bias `15`, 2 mantissa bits, finite maximum `57344.0` (`0x7B`);
  `0x7C/0xFC` are infinity and exponent-all-ones/nonzero-mantissa codes are
  NaN. Overflow follows the IEEE-like format path and produces infinity.
- Subnormals, signed zero, sign preservation, and round-to-nearest-even are
  handled with exact f32 integer decomposition and power-of-two tie rounding.

## Delayed scaling usage

```cpp
#include "fp8/fp8.hpp"

fp8::ScalePolicy policy;
policy.history_length = 8;
policy.aggregation = fp8::AmaxAggregation::Max; // or MostRecent
policy.margin = 0;

fp8::DelayedScaleManager manager(policy);
manager.register_tensor("activation", fp8::Fp8Format::E4M3);

std::vector<float> input = {0.25F, 1.5F, -3.0F};
std::vector<std::uint8_t> output(input.size());

// Uses the scale predicted from previous history, quantizes with it,
// collects this step's unscaled amax, and writes the ring slot.
fp8::QuantizationStats stats = fp8::quantize_and_record(
    manager, "activation", input.data(), output.data(), input.size());

// Roll the window and publish the scale for the next iteration.
fp8::ScaleUpdateResult next_scale = manager.update_scales("activation", step);
```

The published scale is:

```text
scale = fp8_max / (aggregate_amax * 2^margin)
```

`aggregate_amax` is either the maximum over the fixed-length ring or the
most recent observation. Zero/non-finite amax uses `zero_amax_scale`;
computed scales are clamped to `min_scale`/`max_scale`. Zero-amax and
scale-clamp events are reported through `manager.alerts()`.

## Cross-rank reduction and alerts

For a custom distributed backend, wrap `MPI_Allreduce`/NCCL in
`fp8::FunctionAmaxReducer` and pass it to `quantize_and_record`. The reducer
receives the local unscaled `amax` and must return the data-parallel maximum.
For tests or single-process simulation, `fp8::RankAmaxGather` and
`fp8::reduce_amax_max` provide the same MAX reduction.

Each quantization report contains local/global recorded amax, used scale,
zero/subnormal/overflow/NaN counts, and alert flags. `AlertSink` stores
structured events and optionally invokes a callback for runtime logging or
metrics.

## Verification

The test executable enumerates all 256 codes for both formats, verifies
decode/encode identity and special-value classification, checks every
adjacent representable-code tie for RNE behavior, exercises subnormal and
saturation boundaries, and validates four-step window tracking under sudden
amplitude changes for both `MAX` and `MOST_RECENT` aggregation.
