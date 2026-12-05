# ORC RLEv2 / PRESENT C++17 Core

A dependency-free, embeddable C++17 implementation of Apache ORC RLE Version 2
integer streams and the byte-level RLEv1 `PRESENT` stream.

## Implemented Format

- Official 5-bit width code table:
  `1,2,...,16,17,...,24,26,28,30,32,40,48,56,64`.
- `SHORT_REPEAT`: 3..10 repetitions and 1..8 big-endian value bytes; signed
  values use ORC ZigZag before the fixed-width value encoding.
- `DIRECT`: big-endian compact bit packing, all official width codes, and
  signed ZigZag encoding.
- `PATCHED_BASE`: signed/unsigned base subtraction, 95th-percentile low width,
  high-part `(gap, patch)` entries, combined gap/patch fixed-width packing, and
  zero-patch continuation for gaps above 255.
- `DELTA`: base value, ZigZag LEB128 first delta, direction sign, packed
  unsigned following deltas, and the width-code-zero fixed-step case.
- `PRESENT`: byte RLEv1 controls `0..127` for `control + 3` runs and
  `-1..-128` for literal runs of length `-control`.
- Nullable columns encode only PRESENT-valid values into RLEv2 and restore the
  original NULL slots during decoding.
- `encode_stream_*` uses 512-value lookahead blocks and compares exact
  candidate encoded sizes across enabled submodes.

The test suite includes the official ORC vectors for `SHORT_REPEAT`
`[10000 x5] -> 0a 27 10`, `DIRECT`
`[23713,43806,57005,48879] -> 5e 03 5c a1 ab 1e de ad be ef`, and `DELTA`
`[2,3,5,7,11,13,17,19,23,29] -> c6 09 02 02 22 42 42 46`.

## Layout

- `include/orc_rle2/orc_rle2.hpp`: public API.
- `src/orc_rle2.cpp`: codec and adaptive selector implementation.
- `tests/test_orc_rle2.cpp`: standalone assertion suite and CTest target.

## Build and Test

```sh
cmake -S . -B build
cmake --build build -j2
ctest --test-dir build --output-on-failure
./build/test_orc_rle2
```

The library and test target use:

```text
-std=c++17 -Wall -Wextra -Wconversion -Werror
```

The code uses only the C++ standard library.

## Quick Example

```cpp
#include "orc_rle2/orc_rle2.hpp"

#include <limits>
#include <optional>
#include <vector>

using namespace orc_rle2;

int main() {
    std::vector<std::int64_t> values = {
        -1, 0, 1, 2, 1000000, std::numeric_limits<std::int64_t>::min()};

    StreamReport report;
    std::vector<std::uint8_t> encoded = encode_stream_signed(values, {}, &report);
    std::vector<std::int64_t> decoded = decode_rle_v2_signed(encoded);

    std::vector<std::optional<std::int64_t>> column = {
        10, std::nullopt, 20, std::nullopt, 30};
    NullableInt64Column nullable = encode_nullable_i64(column);
    auto restored = decode_nullable_i64(nullable.present, nullable.data);
    return decoded == values && restored.size() == column.size() ? 0 : 1;
}
```

For direct submode control, use `encode_short_repeat_signed`,
`encode_direct_signed`, `encode_patched_base_signed`, or
`encode_delta_signed`; `decode_next_run` decodes one self-contained run and
reports its mode and consumed byte count.
