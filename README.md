# kfifo-cpp — embeddable lock-free SPSC ring buffers (C++17)

A header-only C++17 implementation of the Linux kernel `kfifo` design for
high-throughput telemetry/tracing pipelines: a power-of-two byte ring plus a
variable-length record layer, using only the C++ standard library and
`<atomic>`. Everything builds clean with
`-Wall -Wextra -Wconversion -Wsign-conversion -Werror`.

## Layout

```
include/kfifo/
  kfifo_span.hpp      Segment / ScatterView scatter-gather views + copy helpers
  kfifo_bytes.hpp     KfifoBytes  — lock-free SPSC byte stream
  kfifo_record.hpp    KfifoRecord — framed variable-length records (1/2/4-byte header)
tests/                unit + wrap + multi-million record concurrency tests
examples/             zero-copy telemetry producer/consumer demo
```

## Core mechanics

### `KfifoBytes`

- Capacity is fixed at construction and must be a power of two in `[2, 2^31]`.
- Producer index `in` and consumer index `out` are `std::atomic<uint32_t>`
  and grow monotonically; they are never reset modulo the capacity. Physical
  slots are addressed with `index & mask`, so the natural
  `0xFFFFFFFF -> 0x00000000` unsigned wrap is handled for free.
- Occupancy is the unsigned subtraction `in - out` (defined to wrap mod 2^32),
  which removes the classic full/empty ambiguity without wasting a slot.
- Memory ordering is exactly acquire/release, never `seq_cst`:
  producer publishes payload writes with a release store of `in`; the
  consumer acquire-loads `in`. The consumer release-stores `out`; the
  producer acquire-loads `out` when computing free space. Same-side accesses
  are relaxed.
- Writes and reads that cross the physical end of the array are served as a
  two-segment scatter-gather view; no bounce buffer is needed.

### `KfifoRecord<HeaderBytes>`

- `HeaderBytes` is `1`, `2` or `4` and selects a fixed-width little-endian
  length prefix that counts payload bytes (the header itself excluded).
- A record is `[length prefix][payload]` and is all-or-nothing: if header +
  payload do not fit, the push fails immediately and the ring is untouched
  (half-written records are impossible).
- Zero-copy API: `reserve_record()` returns a payload-only
  `MutableScatterView` (the prefix is staged and published together at
  `commit_record()`); `peek_record()` returns a read-only
  `ConstScatterView` without consuming; `consume_record()`, `skip_record()`,
  `skip_records(n)` and the visitor-based `drain()` provide single and batch
  consumption with a single release store per batch.
- The length prefix itself may straddle the physical end; framing always
  goes through the two-segment views.

### Scatter-gather spans

`SegmentT<T>` is one contiguous fragment; `ScatterViewT<T>` holds at most
two and supports logical indexing, `drop_prefix()` and free
`copy_in()`/`copy_out()` helpers that walk both fragments. Views are cheap
value types that borrow ring storage; they never own memory.

## Threading contract

Strict SPSC: exactly one producer thread may call `push`/`reserve_*`/
`commit_*`, and exactly one consumer thread may call `pop`/`peek*`/
`consume*`/`skip*`/`drain`. `reset()`/`debug_reset_at()` require both
threads to be quiescent.

## Building and testing

```sh
make test                       # direct Makefile build + all suites
# or
cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure
./build/telemetry_demo
```

The concurrency scale can be overridden for quick/slow runs:

```sh
KFIFO_TEST_RECORDS=10000000 ./build-make/test_concurrency
```

### What the tests cover

- `test_kfifo_bytes`: push/pop, full/empty boundaries, oversize rejection,
  physical-end two-segment split, zero-copy reserve/commit, forced wrap at
  `0xFFFFFFF0`/`0xFFFFFFF8` with geometry checks, and a natural 2^32 wrap
  driven purely through ordinary push/pop traffic on a 4-byte ring.
- `test_kfifo_record`: all three header widths, framing of zero-length
  records, all-or-nothing rejection at the exact full boundary, prefix and
  payload straddling the physical end, `peek`/`skip`/batch `drain`,
  zero-copy reserve/commit, plus a 30k-iteration shadow-queue fuzz test
  parked at the uint32 wrap boundary.
- `test_concurrency`: two-thread SPSC runs over millions of random-length
  records (default 2,000,000 for the 2-byte header mode) where every frame
  carries a sequence number and an IEEE CRC-32; the consumer verifies order
  and integrity per record. A byte-level SPSC block test is included too.

Sanitizer builds (ASan/UBSan/TSan) have been used during development; TSan
reports no data races.

## Minimal usage

```cpp
#include "kfifo/kfifo_record.hpp"

kfifo::KfifoRecord<2> ring(4096);

// producer: zero-copy reservation
auto slot = ring.reserve_record(sizeof(Event));
kfifo::copy_in(slot, &event, sizeof(Event));
ring.commit_record(slot);

// consumer: non-destructive peek then explicit consume
if (auto view = ring.peek_record(); !view.empty()) {
    Event out{};
    kfifo::copy_out(&out, sizeof(out), view);  // handles both segments
    ring.consume_record(view);
}
```
