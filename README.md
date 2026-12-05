# Bit-Sliced Index Kernel (C++17)

A dependency-free, embeddable C++17 Bit-Sliced Index (BSI) for high-cardinality
64-bit integer columns. It provides vertical bit planes, compressed hybrid
bitmaps, O(bit-depth) MSB-to-LSB range comparison, popcount-weighted `SUM` /
`AVG`, MSB-greedy `Top-K` / `Bottom-K`, and transposed batch merge.

The library uses only the C++ standard library. `__uint128_t` / `__int128_t`
are used for the 128-bit accumulator on the supported GCC/Clang targets.

## Build and Test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The strict target flags are:

```text
-Wall -Wextra -Wconversion -Werror
```

The test binary builds a deterministic 100,000-row signed dataset containing
`INT64_MIN`, `INT64_MAX`, `-1`, `0`, `1`, duplicated tie values, and `NULL`s.
It also builds a 100,000-row unsigned dataset and checks bitmap primitives,
tie cutoff, dynamic depth, in-place updates/deletes, and transposed merge.
Every comparison, NULL predicate, aggregate, and ranked result is compared
with a brute-force full-table oracle.

## Layout

- `include/bsi/bitmap.hpp` — hybrid chunked bitmap public interface.
- `src/bitmap.cpp` — sparse sorted-offset containers and dense word containers,
  bitwise operations, popcount intersection, shift/merge, and compaction.
- `include/bsi/bit_sliced_index.hpp` — BSI public API and result types.
- `src/bit_sliced_index.cpp` — encoding, MSB comparison state machine,
  aggregation, greedy Top/Bottom-K, mutation, and batch transposed merge.
- `tests/test_bsi.cpp` — over one million consistency checks against brute force.

## Encoding

- `Encoding::Unsigned`: stored code is the `uint64_t` value.
- `Encoding::SignedOffset`:
  `code = static_cast<uint64_t>(value) ^ 0x8000000000000000`.

This sign-bit/bias transform is order-preserving: `INT64_MIN` maps to `0`,
`-1` maps to `2^63 - 1`, `0` maps to `2^63`, and `INT64_MAX` maps to
`UINT64_MAX`. Therefore the same MSB-to-LSB comparator implements exact signed
ordering, including negative values and both extremes.

Each index has:

- one vertical bitmap per required encoded bit (`slices()[i]` is bit `i`,
  weight `2^i`);
- `existenceBitmap()` / EBM, with one set bit for each non-`NULL` value;
- `aliveBitmap()`, used to distinguish existing rows from deleted rows;
- row metadata for exact decode and deterministic tie handling.

Bit depth expands when a larger code is inserted and shrinks after
update/delete when the maximum live code width decreases.

## Quick Start

```cpp
#include "bsi/bit_sliced_index.hpp"

using namespace bsi;

BitSlicedIndex index(100000, Encoding::SignedOffset);

for (std::size_t row = 0; row < 100000; ++row) {
    if (row % 17 == 0) {
        index.setNull(row);
    } else {
        index.setSigned(row, static_cast<std::int64_t>(row) * 7 - 1000);
    }
}

Bitmap candidate(100000, true);

Bitmap result = index.betweenSigned(
    candidate,
    static_cast<std::int64_t>(-5000),
    static_cast<std::int64_t>(5000));

std::vector<std::size_t> matching_rows = result.setBits();

AggregateResult aggregate = index.aggregate(candidate);

std::vector<std::size_t> top_100 = index.topKRows(candidate, 100);
std::vector<std::size_t> bottom_100 = index.bottomKRows(candidate, 100);
```

`Bitmap(n, true)` creates a candidate bitmap with all `n` row bits set.
Arbitrary candidate bitmaps produced by other indexes or filters can be passed
directly; the BSI always intersects them with `alive` and EBM before evaluating
value predicates or aggregates.

## Query Operators

```cpp
index.compareSigned(filter, bound, CompareOp::Equal);
index.compareSigned(filter, bound, CompareOp::NotEqual);
index.compareSigned(filter, bound, CompareOp::Less);
index.compareSigned(filter, bound, CompareOp::LessEqual);
index.compareSigned(filter, bound, CompareOp::Greater);
index.compareSigned(filter, bound, CompareOp::GreaterEqual);

index.betweenSigned(filter, low, high);
index.nullRows(filter);
index.nonNullRows(filter);
```

The comparator scans planes from the highest required bit to bit zero while
maintaining disjoint `GT`, `LT`, and `EQ` bitmaps. At each bit, rows still equal
to the bound prefix are partitioned by the current plane bit and the query
bound bit. The final relation is projected into each SQL-style operator. Query
bounds wider than the current depth are handled as implicit zero high planes.

## Aggregation and Ranking

For active rows `A = filter ∩ alive ∩ EBM`, the encoded sum is computed without
decoding values:

```text
encoded_sum = Σ_i 2^i * popcount(slice[i] ∩ A)
```

The accumulator is 128-bit. For signed-offset indexes, the logical signed sum is
`encoded_sum - count * 2^63`; `average` is returned as `long double`.

`topKRows` and `bottomKRows` use MSB-first greedy bitmap pruning. At each bit,
the preferred bit group is either accepted wholesale when it contains fewer
than the remaining slots or retained as the only candidate group when it contains
enough rows. Equal-value cutoff ties are resolved deterministically by ascending
row id; returned rows are sorted by value order and then row id.

## Mutation and Merge

```cpp
index.setSigned(row, new_value); // overwrite one row's vertical planes
index.setNull(row);               // turn one row into NULL
index.deleteRow(row);             // remove one row from alive/EBM/plane bits
index.compact();                  // convert sparse/dense chunks as needed

BitSlicedIndex merged = BitSlicedIndex::mergeTransposed(left, right);
```

`mergeTransposed` concatenates disjoint row batches: the second batch is shifted
by the first batch's row count, and every corresponding EBM/alive/bit plane is
merged with shifted bitmap OR operations. The merged index retains row metadata
and normalizes its bit depth.

## Bitmap Compression

Each 1024-row chunk chooses:

- a sorted `uint16_t` offset array when it has at most 64 set bits; or
- 16 packed `uint64_t` words for denser chunks.

Bitwise operations load sparse chunks into word arrays, compute results with
`uint64_t` operations and popcount, and store each result back in the smaller
representation. `compact()` re-evaluates representation choice after bulk
construction or mutation.

## Verification Result

```text
Total checks: 1019191, failures: 0
ALL BSI TESTS PASSED
100% tests passed
```
