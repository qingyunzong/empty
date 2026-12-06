# Embeddable C++17 blk-mq sbitmap tag allocator & multi-queue merge/dispatch library

A header-only, standard-library-only (`<atomic>`, `<mutex>`, `<map>`, ...)
implementation of the core Linux `blk-mq` data paths: a layered, cache-line
aligned `sbitmap` tag allocator with batched wakeups, a CPU->hardware-queue
topology with hot-plug re-mapping, an LBA elevator that performs
front/back/cascade merges behind barrier and size guards, and the full
submit -> dispatch -> busy-requeue -> complete state machine.

## Layout

| Header | Responsibility |
| --- | --- |
| `include/blkmq/tags.hpp` | Lock-free `SbitmapQueue`: aligned words, normal + reserved tag pools, per-CPU alloc hints, dynamic `shallow_depth`, `wake_batch` batching, blocking allocation with timeouts. |
| `include/blkmq/topology.hpp` | `CpuTopology`: many-to-one `ctx -> hctx` mapping, atomic hot-plug `remap()` / `set_nr_cpus()` under a `shared_mutex`. |
| `include/blkmq/request.hpp` | `Request`, `Op` (read/write/FUA/FLUSH), `ReqState`, `BlkStatus`. |
| `include/blkmq/elevator.hpp` | Per-hctx `Elevator`: front merge, back merge, cascaded attempt merge, FUA/FLUSH barrier split, `max_sectors`/`max_segments` limits, overlap rejection. |
| `include/blkmq/blockmq.hpp` | `BlockMQ` facade wiring tags + topology + per-hctx elevators, a stable request free-list, and the dispatch/requeue/complete state machine. |

## Key design points

- **Lock-free fast path.** Allocation clears a free bit with one
  `compare_exchange_weak` per 64-bit word; the CAS's updated value is reused on
  retry so no extra load can alias another core's bit. Free is an atomic
  bit-set. Blocking is isolated behind per-queue mutex/condvar on the slow path.
- **Cache-line isolation.** `SbitmapWord`, `AllocHint` and `SbqWaitState` are
  64-byte aligned; per-CPU random/round-robin hints keep distinct cores on
  distinct words/bits to avoid cross-core ping pong.
- **Two tag segments.** Normal tags `[0, normal_depth)` and reserved tags
  `[normal_depth, nr_tags)` are independent bitmaps. `shallow_depth` restricts
  async writes to a prefix of the normal pool so sync reads always retain
  headroom (anti-starvation); the cap is enforced per word, never exposing a
  tag above the shallow limit.
- **Batched wakeup (`wake_batch`).** Frees accumulate on an `SbqWaitState`;
  one waiter is woken only when the watermark is reached and no batch is
  already spinning, eliminating the thundering herd while guaranteeing no lost
  wakeup (a failed spinner hands the slot to the next waiter).
- **Elevator correctness.** Only same-direction, exactly-adjacent requests
  merge; `FLUSH`/`FUAWrite` barriers never merge and block merges across their
  LBA; `max_sectors`/`max_segments` cap each surviving request; overlapping
  (non-adjacent) bios are rejected. Coverage is recomputed from boundaries on
  every fold, so total sectors and covered LBA ranges are conserved.
- **Stable request storage.** Request objects live in an address-stable
  free-list independent of tag lifetime, so a tag freed by a merge can be
  recycled without corrupting a surviving in-flight request. Requeue keeps the
  original tag and pushes the request to the dispatch head.

## Build and test

Strict flags used everywhere:
`-std=c++17 -Wall -Wextra -Wconversion -Wsign-conversion -Wshadow -Werror`.

```sh
# CMake
cmake -S . -B build && cmake --build build -j
(cd build && ctest --output-on-failure)

# or plain make
make test
```

The single binary `blkmq_tests` contains 22 cases:

- sbitmap exhaustion/uniqueness, reserved-pool isolation, shallow cap,
  multi-threaded no-duplicate stress, batched wakeup watermark, timeout;
- elevator back/front/cascade merge, direction mismatch, FUA/FLUSH barrier
  split, sector/segment limits, shuffled fuzz conservation and capped-boundary
  conservation (every LBA covered exactly once);
- topology many-to-one mapping, hot-plug remap/CPU growth, concurrent lookups
  during remapping;
- end-to-end 8-producer/1-driver pipeline with requeues, shallow
  anti-starvation, hot-plug preserving in-flight requests, and a race-free
  owner oracle asserting zero duplicate tag allocation with every tag and
  request slot returned at shutdown.

The library is also verified under ThreadSanitizer and
AddressSanitizer/UBSan (LeakSanitizer disabled where the sandbox blocks
ptrace).

## Minimal usage

```cpp
#include "blkmq/blockmq.hpp"
using namespace blkmq;

BlockMQ mq(BlkMqConfig{/*nr_cpus=*/8, /*nr_hw_queues=*/4,
                       /*queue_depth=*/128, /*reserved=*/16,
                       /*shallow=*/96, /*wake_batch=*/8});

int tag = mq.alloc_tag(/*cpu=*/0, /*async_write=*/true);
if (tag != SbitmapQueue::kNoTag) {
  Request* r = mq.submit_tagged(tag, 0, Op::kWrite,
                                /*sector=*/128, /*sectors=*/4, /*segments=*/1);
  for (Request* d : mq.dispatch(r->hctx)) {
    if (device_busy()) mq.requeue(d);   // keeps d->tag
    else               mq.complete(d);  // releases the tag
  }
}
```
