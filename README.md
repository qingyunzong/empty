# Ribbon Filter for LSM-Tree SST

A self-contained C++17 Ribbon Filter build/query core. It uses the GF(2)
banded linear-system construction described for RocksDB-style Ribbon filters:
a 64-bit coefficient row, an `r`-bit fingerprint, incremental row-echelon
elimination, reverse back-substitution, compact `r`-bit packing, seed
switching, and narrow-boundary layered bumping.

The public headers depend only on the C++ standard library. The CMake targets
compile with `-Wall -Wextra -Wconversion -Werror -Wpedantic`.

## Build and test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
ctest --test-dir build --output-on-failure

./build/ribbon_bench 100000 8 1000000
```

The test binary covers:

- Direct `ctz`-driven GF(2) elimination, consistent dependencies, and
  inconsistent linear-conflict rejection.
- Reverse back-substitution and `r = 7, 8, 10` packed-word round trips.
- 100,000-key filters for `r = 7, 8, 10` with zero false negatives.
- Large independent non-member query sets and measured FPR near `2^-r`.
- Space comparison against an optimally sized Bloom filter for the same `r`.
- A 100,000-key `1.000x` primary-slot overload case with hundreds of conflicts,
  narrow bump boundaries, and one convergent fallback Ribbon tier.
- A smaller highly overloaded case that exercises the same routing path.

## Quick API

```cpp
#include "ribbon/ribbon_filter.hpp"

std::vector<std::string> keys = {"user:1", "user:2", /* ... */};

ribbon::RibbonFilterConfig config;
config.fingerprint_bits = 8;          // Try 7, 8, or 10.
config.primary_overload_permille = 1030; // 1.030x primary slots.
config.seed_attempts = 4;
config.bump_block_width = 16;

ribbon::RibbonFilter filter(config);
filter.build(keys);

if (filter.contains("user:1")) {
    // The SST may contain the key.
}

const ribbon::RibbonBuildStats& stats = filter.stats();
size_t persistent_bytes = filter.compactBytes();

std::vector<uint8_t> image = filter.serialize();
ribbon::RibbonFilter restored = ribbon::RibbonFilter::deserialize(image);
bool same = restored.contains("user:1");
```

The lower-level system is also available:

```cpp
ribbon::RibbonSystem system(/* slot_count */ 103000, /* fingerprint_bits */ 8);
ribbon::Equation equation =
    ribbon::makeEquation("user:1", 8, /* seed */ 0x...ULL, 103000);

bool placed = system.insert(equation);
ribbon::BitPackedWords packed = system.packSolution();
ribbon::RibbonLayer layer = ribbon::RibbonLayer::fromSystem(system);
bool hit = layer.matchesEquation(equation);
```

## Implementation layout

- `include/ribbon/ribbon.hpp`
  - Deterministic SplitMix64/FNV-derived key hashing and `(start, c, b)` generation.
  - `RibbonSystem`: per-slot 64-bit pivot coefficient rows and `r`-bit RHS values.
  - `ctz` pivot selection, normalized pivot rows, XOR elimination, and conflict return.
  - Reverse-order back-substitution into `r`-bit solution words.
  - Bit-compressed `BitPackedWords` and branchless masked XOR aggregation in `RibbonLayer`.
- `include/ribbon/ribbon_filter.hpp`
  - Multi-seed primary construction and best-conflict candidate selection.
  - Standard `1.03x` primary slot sizing.
  - Conflict collection, sorted narrow-block `BumpBoundary` metadata, and binary routing.
  - Smaller seeded fallback Ribbon tiers with escalating slot factors and a
    final exact emergency set only for pathological unresolved inputs.
- `include/ribbon/bloom_filter.hpp`
  - Same-target Bloom comparator with `m = n*r/ln(2)` bits and `k = r` hashes.
- `tests/test_ribbon.cpp`
  - Deterministic correctness, binary keys, serialization round trips, FPR, space, and integration checks.
- `bench/ribbon_bench.cpp`
  - Command-line build, member-check, FPR, throughput, and space report.

## Measured results in this environment

Release build on the supplied container, deterministic keys and seeds:

| Case | Keys | Non-member queries | False negatives | Measured FPR | Expected `2^-r` | Ribbon compact | Ribbon bits/key | Bloom ratio |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `r=7`, `1.03x` | 100,000 | 500,000 | 0 | 0.007646 | 0.007812 | 90,649 B | 7.252 | — |
| `r=8`, `1.03x` | 100,000 | 1,000,000 | 0 | 0.003966 | 0.003906 | 103,600 B | 8.288 | 0.718 |
| `r=10`, `1.03x` | 100,000 | 1,000,000 | 0 | 0.001069 | 0.000977 | 129,448 B | 10.356 | — |
| `r=8`, `1.000x` primary + bump | 100,000 | 500,000 | 0 | 0.004106 | 0.003906 | 105,862 B | 8.469 | 0.734 |

For the `r=8` comparison Bloom filter, `m = 1,154,157` bits and `k = 8`; its
measured FPR was approximately `0.003822` on the same query namespace. The
default Ribbon layout uses about 28% less compact space at matched FPR.

Query throughput in the test/benchmark runs was roughly `4.5–6.5M`
non-member checks/s per core for the generic packed implementation, while
member checks short-circuit after the primary solved layer.

## Correctness note

A random coefficient dependency can make one seed's linear system inconsistent
with its random fingerprints. The builder does not silently drop such keys:
it tries independent seeds, retains the best primary system, routes the
remaining conflicts through compact bump boundaries, and encodes them in
fallback Ribbon layers. Query evaluation checks the primary layer and then the
routed fallback chain, so every inserted key remains a true positive.
