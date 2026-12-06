# vmig — C++17 Pre-Copy/Post-Copy Live Migration Library

An embeddable, pure-C++17 implementation of the control-plane state machine for
QEMU/KVM-style VM live migration. It uses only the C++ standard library and
pthreads; the in-process memory/transport model is deterministic enough for
unit and concurrency tests while preserving the important migration semantics.

## Features

- Atomic `dirty_bitmap` double-buffer exchanger with snapshot-and-clear.
- Zero-page detection and compressed zero-page transfer markers.
- EMA dirty-rate and observed link-throughput estimators plus downtime budget.
- Complete Pre-Copy loop: initial full scan, iterative dirty rounds, dynamic
  stop decision, stepped Auto-Converge throttle, and Stop-and-Copy.
- Post-Copy scheduler with strict high-priority fault queue, sequential
  background scan, fault coalescing, and authoritative `received_bitmap`.
- Late/background duplicate packet discard and per-page delivery locking.
- Multithreaded guest-write simulator and concurrent Userfaultfd-style fault
  generator.
- Pure-standard SHA-256 and page-by-page source/target verification plus a
  streaming full-memory digest.
- Strict build flags: `-Wall -Wextra -Wconversion -Wpedantic -Werror`.

## Layout

- `include/vmig/types.hpp` — configuration, phases, statistics.
- `include/vmig/bitmap.hpp` — atomic bitmap and double-buffered dirty log.
- `include/vmig/page_memory.hpp` — coherent guest RAM, frames, target bitmap.
- `include/vmig/rate.hpp` — EMA rates, downtime estimate, bandwidth shaper.
- `include/vmig/throttle.hpp` — interruptible throttle gate and ladder controller.
- `include/vmig/scheduler.hpp` — Post-Copy two-priority scheduler.
- `include/vmig/engine.hpp` — Pre-Copy/Post-Copy migration state machine.
- `include/vmig/workload.hpp` — concurrent writer and fault generators.
- `include/vmig/verify.hpp` / `include/vmig/sha256.hpp` — verification and SHA-256.
- `src/` — library implementation.
- `tests/migration_tests.cpp` — CTest integration and stress tests.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
cd build && ctest --output-on-failure
./build/vmig_tests
```

The test binary exits non-zero if any check fails. The CTest timeout is 60
seconds. The suite has been repeatedly run (50 iterations) and under
ThreadSanitizer.

Optional sanitizer build:

```sh
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -g -O1' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build build-tsan -j
cd build-tsan && TSAN_OPTIONS='halt_on_error=1' ./vmig_tests
```

## API sketch

```cpp
#include <vmig/vmig.hpp>

using namespace vmig;

MigrationConfig config;
config.page_count = 1024;
config.page_size = kDefaultPageSize;
config.max_downtime = std::chrono::milliseconds(20);
config.auto_converge = true;

MigrationEngine engine(config);
engine.sourceMemory().fillPattern(0x123456789abcdef0ULL);

GuestWriterConfig writer_config;
writer_config.thread_count = 4;

ConcurrentGuestWriter writer(
    engine.sourceMemory(),
    engine.dirtyBitmap(),
    &engine.throttleGate(),
    writer_config);
writer.start();

MigrationResult result = engine.runPreCopy(&writer);
if (!result.ok || !result.verification.ok) {
    // Inspect result.error and result.verification.mismatch_pages.
}
```

A mid-run switch can be requested from another thread with
`engine.requestSwitchToPostCopy()`, or deterministically after N initial pages
with `MigrationConfig::switch_after_initial_pages`. The Pre-Copy call then
quiesces the optional writer, flushes the current dirty log, and returns
`Phase::PostCopy`.

For Post-Copy faults:

```cpp
PostCopyScheduler& scheduler = engine.startPostCopy();

// Guest/page-fault threads call this synchronously.
bool present = scheduler.requestFault(page_id, std::chrono::seconds(5));

MigrationResult post_result = engine.completePostCopy();
```

The scheduler always drains queued high-priority faults before advancing the
background cursor. A fault for a page already in flight is coalesced. When a
background frame reaches `TargetMemory` after an on-demand fetch, the
authoritative received bitmap causes the stale frame to be discarded.

## Test coverage

- `sha256-known-vectors` — SHA-256 known-answer checks.
- `dirty-double-buffer-and-ema` — snapshot/clear exchange, bitmap behavior, EMA
  and downtime arithmetic.
- `zero-page-detection` and `zero-page-compression-migration`.
- `scheduler-priority-and-late-dedup` — exact `[fault-page, background order]`
  delivery order and stale background discard.
- `postcopy-high-concurrency-faults` — 16 gated fault threads, delayed scheduler,
  duplicate coalescing, late injected packet, and full SHA verification.
- `mid-precopy-switch-to-postcopy` — real Pre-Copy partial scan, transition,
  concurrent faults, and final bit-exact verification.
- `auto-converge-high-dirty-rate` — high dirty rate advances throttle ladder and
  converges to Completed with zero SHA mismatches.
- `full-memory-sha256-migration` — eight concurrent writers and all 512 pages
  compared by per-page SHA-256 and full-memory digest.

The library models page transfers in-process; the same scheduling and state
machine can be adapted to a real socket/Userfaultfd transport by replacing the
frame transport boundary while retaining `DirtyBitmapDoubleBuffer`,
`PostCopyScheduler`, and `TargetMemory`.
