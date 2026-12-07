# DDSketch — embeddable C++17 quantile sketch

A dependency-free, header + static-library DDSketch implementation for
server-side latency metrics. It gives a configurable relative-error bound on
every quantile across the full dynamic range (microseconds to minutes),
bounded memory via bucket folding, lock-free multi-threaded ingestion,
lossless merges, and an exponentially decayed sliding window.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build
./build/metrics_demo
```

Outputs:

- `build/libddsketch.a` — the static library to link into your metrics layer.
- `build/ddsketch_tests` — 22 contract tests (also registered with CTest).
- `build/metrics_demo` — embedding example.

The only standard library facilities used are STL containers, atomics and
threads. No third-party dependency is required.

## Components

| Header | Class | Role |
| --- | --- | --- |
| `include/ddsketch/log_mapping.hpp` | `LogMapping` | Logarithmic bucket mapping and representatives |
| `include/ddsketch/dense_store.hpp` | `DenseStore` | Bounded dense integer-count storage with folding |
| `include/ddsketch/ddsketch.hpp` | `DDSketch` | Single-threaded sketch and quantile queries |
| `include/ddsketch/sharded_ddsketch.hpp` | `ShardedDDSketch` | Lock-free per-thread shards and merge drain |
| `include/ddsketch/decaying_window.hpp` | `DecayingWindow` | Ring of sub-windows with exponential time decay |

Include `include/ddsketch/ddsketch_all.hpp` for the whole public API.

## 1. Logarithmic mapping and the relative-error bound

For `0 < alpha < 1` define

```
gamma = (1 + alpha) / (1 - alpha)
```

- Samples with `|x|` below `min_indexable` (default: smallest positive normal
  `double`) go to an independent zero bucket.
- Every other positive sample maps to integer bucket
  `k = ceil(log_gamma(x))`.
- Bucket `k` has representative value
  `v(k) = 2 * gamma^k / (gamma + 1)`.

For any sample in bucket `k`, `|v(k) - x| / x <= alpha`, so every quantile
answer (whose rank always selects a bucket containing a real sample) has
relative error at most `alpha`. Negative samples are indexed by magnitude.

## 2. Bounded folding with exact count conservation

`DenseStore(max_bins, fold_mode)` keeps at most `max_bins` contiguous
buckets. Once full, incoming indices outside the window are folded:

- `FoldMode::TowardLow` — collapse the lowest bins into the low edge,
  keeping high quantiles (P99/P999) precise.
- `FoldMode::TowardHigh` — collapse the highest bins into the high edge,
  keeping low quantiles precise.

All counts are `int64_t` and folding is pure integer addition, so the total
sample count is conserved exactly with no floating-point accumulation drift.

## 3. Lock-free sharded writes and commutative merge

Each worker thread registers an exclusive shard (slot) on first use, so the
`record()` path never touches another thread's data and never takes a mutex.
A shard is a single sketch behind an atomic lock word acquired with a CAS
retry (bounded backoff); the merger uses the same CAS to drain a shard
safely. The protocol cannot deadlock and writers are never blocked on a
system call.

`merge()` drains every shard into a losslessly sized accumulator. Merging
sketches of the same precision is associative and commutative. A merge with
a different `alpha`, zero threshold, or fold mode throws
`std::invalid_argument` instead of silently corrupting results.

Choose `shard_count >= number of worker threads`; exceeding the capacity
throws `std::runtime_error` rather than sharing a slot.

## 4. Exponentially decayed sliding window

`DecayingWindow(alpha, window_slices, slice_seconds, decay_lambda)` keeps a
ring of sub-window sketches, one per fixed time slice. Stale slots are reset
lazily on reuse. A quantile query at time `now` weights each retained bucket
count by

```
exp(-decay_lambda * age_seconds)
```

Weighted sums use Kahan compensated summation. `q` is clamped to `[0, 1]`,
with `q = 0` and `q = 1` selecting the extreme buckets directly; an empty or
fully expired window returns `NaN`.

## Minimal usage

```cpp
#include "ddsketch/ddsketch_all.hpp"

ddsketch::ShardedDDSketch collector(/*alpha=*/0.01, /*shards=*/16);
collector.record(request_latency_us);          // lock-free hot path

ddsketch::DDSketch snapshot = collector.merge();
double p99  = snapshot.quantile(0.99);
double p999 = snapshot.quantile(0.999);

ddsketch::DecayingWindow window(0.01, 10, 1.0, 0.2);
window.record(request_latency_us, now_seconds);
double decayed_p90 = window.quantile(0.90, now_seconds);
```

## Verification coverage

The suite under `tests/` covers all four contracts, including a six-decade
log-uniform distribution for the quantile error bound, random folding stress
for count conservation, an 8-thread concurrent writer/merger test for
lossless sharding, and ring-expiration/decay-weight checks. The library and
tests also run clean under AddressSanitizer, UndefinedBehaviorSanitizer and
ThreadSanitizer.
