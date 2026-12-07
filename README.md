# CLAY C++17 erasure codec

A dependency-free, header-only implementation of Coupled-Layer (CLAY)
erasure codes for distributed object storage. The codec turns an
`(k, m, d)` configuration into `q = d - k + 1` layers of pairwise
coupling, `t = ceil((k + m) / q)` coupling dimensions, and
`alpha = q^t` sub-packets per node.

The implementation contains:

- A built-in `GF(2^8)` implementation using the primitive polynomial
  `x^8 + x^4 + x^3 + x^2 + 1` (`0x11d`), with exponent/log tables.
- A systematic Vandermonde Reed-Solomon MDS layer over the built-in field.
- `PFT` and `PRT`, the reversible pairwise coupling transforms applied across
  the stacked sub-packet layers.
- Layered encoding: independent systematic MDS encoding per layer, followed by
  PFT to produce the stored coupled sub-packets.
- Single-node repair from exactly `d` helpers, with only `alpha / q` aligned
  sub-packets read from each helper. The repair path never touches the other
  sub-packets.
- General decoding of up to `m` simultaneous node erasures, plus message
  (`k` data chunk) extraction through PRT and the systematic MDS layer.

There are no external libraries, RNGs, global registries, or filesystem
dependencies in the codec.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The executable test suite covers several `(k, m, d)` sets, including `d = k`,
`d = k + m - 1`, both data and parity failures, byte-for-byte round trips,
strict sub-packet read accounting, and recovery from `m` simultaneous
erasures.

## Usage

```cpp
#include <clay/clay.hpp>

clay::ClayCode codec(8, 4, 11);   // k=8, m=4, d=11, q=4, alpha=64

// Each data chunk is alpha * width bytes. A width of one means one byte
// per sub-packet.
clay::Chunks data(codec.k(), clay::Chunk(codec.alpha()));
// ... fill data ...
clay::Chunks stored = codec.encode(data);

// Simulate losing a whole node.
stored[3].clear();
clay::Chunks recovered_data = codec.decode(stored);

// Or recover the complete codeword, including the failed node.
clay::Chunks recovered_all = codec.decode_all(stored);
```

### Strict single-node repair

The repair plan is explicit, so storage integrations can issue exactly the
intended reads:

```cpp
int failed = 5;
std::vector<int> alive = {0, 1, 2, 3, 4, 6, 7, 8, 9, 10, 11};
auto helpers = codec.choose_helpers(failed, alive);
auto plan = codec.plan_single_repair(failed, helpers);

auto chunk = codec.repair(plan, [&](int node, std::size_t subpacket) {
    // Fetch only this sub-packet from this helper. The codec never calls the
    // reader for any other (node, subpacket) pair.
    return backend.read_subpacket(node, subpacket);
});
```

For a plan, `plan.reads.size() == d * alpha / q`. Each helper appears exactly
`alpha / q` times, and every requested sub-packet index has the digit at the
failed node's `y` dimension equal to the failed node's `x` coordinate.

## Parameter notes

The canonical FAST'18 CLAY construction defines an exact
information-theoretic repair plan when every `y`-section is complete, which
holds when `q` divides `k + m`. All examples above satisfy this condition.

For a shortened tail section (`q` does not divide `k + m`), encoding,
multi-node decoding, and round trips remain available. A shortened section has
no complete pairwise structure, so `supports_optimal_repair(node)` returns
`false` for nodes in that section and `plan_single_repair` rejects them rather
than reading sub-packets outside the promised plan. This keeps the strict I/O
contract honest for every accepted repair.

Node indices are physical nodes `0..n-1`. Their coordinates are
`x = node % q`, `y = node / q`.

## API summary

- `Config(k, m, d)` and `Config(k, m)` (default `d = k + m - 1`).
- `ClayCode::encode(Chunks)` and `encode(flat, chunk_size)`.
- `ClayCode::decode(Chunks)` returns the original `k` data chunks.
- `ClayCode::decode_all(Chunks)` returns all `n` codeword chunks.
- `ClayCode::repair(plan, reader)` and `repair(failed, helpers, reader)`.
- `ClayCode::pft`, `prt`, and in-place transform variants.
- Public `q()`, `t()`, `alpha()`, `beta()` accessors.

Missing chunks in `decode`/`decode_all` are represented by empty vectors or
absent `std::optional` entries.
