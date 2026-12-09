# LVE: generation grace barrier, atomic CAS tree, and bitmap crash reconciliation

`lve_core` is an embeddable C++20 kernel for a local engine that separates an
ordered primary-key tree from external append-only large-value log files.

It addresses three failure modes in the reclamation path:

- A reader can still hold an old offset/handle while an old log segment is being
  recycled and payloads are moved to a new segment.
- A conditional pointer rewrite can race with readers loading a tree leaf.
- A crash in the middle of migration can lose or stale the active large-value
  reference bitmap.

The implementation is Linux/POSIX-oriented and has no third-party dependencies.

## Components

- `include/lve/generation_barrier.hpp`: per-reader generation slots and
  `wait_grace()`; old-generation read scopes are drained before detached handles
  and segment files are destroyed or unlinked.
- `include/lve/ordered_key_tree.hpp`: ordered `std::map<Key, Node>` tree whose
  leaf publishes an immutable `ValueHandle*` with atomic CAS.
- `include/lve/log_segment.hpp` and `src/log_segment.cpp`: framed, CRC-protected
  append-only segment files, `fsync`, and concurrent `pread` range reads.
- `include/lve/meta_journal.hpp` and `src/meta_journal.cpp`: CRC-framed metadata
  journal for records, key commits, migration transactions, completion, and
  segment retirement.
- `include/lve/active_bitmap.hpp`, `src/active_bitmap.cpp`, and
  `src/bitmap_store.cpp`: one-bit-per-record active bitmap with checksummed
  atomic snapshot replacement.
- `include/lve/crash_reconciler.hpp` and `src/crash_reconciler.cpp`: scans segment
  frames, replays the journal, rebuilds the exact active bitmap, resolves partial
  migrations, and removes only proven unreferenced/retired segments.
- `include/lve/large_value_engine.hpp` and `src/large_value_engine.cpp`:
  orchestrates put, pinned reads, CAS migration, grace wait, old-segment
  reclamation, and recovery.
- `tests/`: barrier stress, bitmap, concurrent engine/stale-pin, and exhaustive
  subprocess power-cut recovery tests.

## Build and test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The reproducible sanitizer workflow is:

```bash
./scripts/run_checks.sh
LVE_RUN_ASAN=1 ./scripts/run_checks.sh
```

The script keeps builds and temporary roots under `$TMPDIR` when
`LVE_BUILD_ROOT` is not set. The CTest tests also set `LVE_TEST_ROOT` inside
the build directory.

## Concurrency protocol

1. A reading thread creates a `GenerationBarrier::Reader` and obtains a
   `ValuePin`. The pin's read scope announces the current generation before the
   ordered tree leaf is loaded.
2. Migration appends and fsyncs the copied payload in a new segment, persists
   the migration/key commit journal, and then performs
   `Node::handle.compare_exchange_strong(old, new)`.
3. The old handle is added to the retirement set. After all keys in the batch
   have been CAS-replaced, the reclaimer calls `GenerationBarrier::wait_grace()`.
4. `wait_grace()` advances the generation and polls reader slots. It returns
   only after every scope announcing the reclaimed generation has become
   inactive. Scopes entering after the generation advance observe the new
   publication ordering through the generation atomic.
5. Only after that grace period does the engine persist segment retirement,
   unlink the old file, erase the old owned handle, and release the segment.

A `ValuePin` copies a `shared_ptr<LogSegment>` and keeps its read scope alive, so
an old offset read remains valid for the full pin lifetime even when migration is
running on another thread.

## Crash reconciliation

Durable ordering for a migrated key is:

1. append data frame and `fsync` the segment;
2. append `RecordAppended` and `MigrationEntry`/`KeyCommitted` journal frames and
   `fsync` the journal;
3. perform the in-memory atomic CAS;
4. append `MigrationComplete`;
5. atomically replace and fsync the active bitmap snapshot;
6. wait the live grace period;
7. append `SegmentRetired`, unlink the source segment, and fsync the directory.

On open, `CrashReconciler` scans every segment header and record frame, stops at
the first torn or bad-CRC tail, replays valid journal frames, and derives the
latest key-to-record mapping. It then rebuilds the active bitmap from committed
references rather than trusting a possibly lost or torn bitmap snapshot.

A source segment is removed during recovery only when a completed/retired
migration proves it is obsolete and no latest key reference points into it. A
partial migration keeps both the old segment and already-committed new records;
the recovered engine can call `migrate_all_active()` to finish moving all
current references.

The power-loss test re-executes itself as a child and injects `_exit(42)` at
every instrumented hook index. The parent then runs reconciliation, opens the
recovered engine, verifies every payload and bitmap count, and performs another
full migration. It also deletes and corrupts the bitmap snapshot before
reconciliation.

## Embedding example

```cpp
#include "lve/large_value_engine.hpp"

using namespace lve;

auto engine = LargeValueEngine::open("/var/lib/my-engine");
engine->put(42, payload);

GenerationBarrier::Reader reader(engine->barrier());
if (auto pin = engine->pin(42, reader)) {
    std::vector<std::byte> value = pin->read_verified();
    // The pin may outlive a concurrent migrate_all_active() call.
}

MigrationResult moved = engine->migrate_all_active();
```

## Validation performed in this workspace

- `./scripts/run_checks.sh`: fresh normal C++20 build passes all four CTest
  executables; the ThreadSanitizer build passes the barrier stress test and
  concurrent engine/stale-pin test with no sanitizer report.
- A separate stronger ThreadSanitizer run passed `lve_test_engine_race` with
  16 migrations and 8 reader threads (`11421` verified reads).
- A final AddressSanitizer + UBSan CTest run on the completed tree passes all
  four executables with `detect_leaks=0`; this sandbox's LeakSanitizer cannot
  use its ptrace-based detection.
- Power simulation exercises every instrumented crash hook in a fresh
  subprocess; each recovery verifies all five payloads, the active bitmap,
  missing-record state, and a follow-up full migration. Bitmap deletion and
  corruption are also reconciled successfully. The exhaustive power-loss
  executable also passes under ThreadSanitizer.
