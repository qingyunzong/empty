# DRBD-style Activity Log & Resync Library (`drbdal`)

An embeddable, standard-library-only C++17 library implementing the data
structures a block replication engine needs to avoid synchronous full-disk
bitmap updates on every write:

1. A reference-counted active-extent LRU cache (the DRBD Activity Log).
2. A crash-recoverable ring of AL transactions with magic + CRC32C framing.
3. The reconnect UUID-generation handshake that decides incremental sync,
   reverse sync, skip, full resync or split-brain rejection.

Everything builds with `-Wall -Wextra -Wconversion -Wpedantic -Werror`.

## Geometry

- Block size: 4 KiB (`drbdal::kBlockSize`).
- Extent size: 4 MiB = 1024 blocks (`drbdal::kExtentBlocks`).
- AL ring slot: one fixed 48-byte transaction record; the ring size and the
  cache capacity (`al_extents`) are independently configurable.

## Components

| Header | Purpose |
| --- | --- |
| `include/drbdal/crc32c.hpp` | Software CRC-32C (Castagnoli), no intrinsics. |
| `include/drbdal/bitmap.hpp` | Per-4-KiB-block out-of-sync bitmap (`markExtent`, `merge`). |
| `include/drbdal/storage.hpp` | `IAlStorage` with memory and file backends. |
| `include/drbdal/transaction_log.hpp` | Ring AL log: serialize, append, recover by sequence scan. |
| `include/drbdal/al_cache.hpp` | Thread-safe refcounted LRU plus STARVED backpressure. |
| `include/drbdal/uuid.hpp` | Current/Bitmap/History UUID sets and generation rollover. |
| `include/drbdal/sync_protocol.hpp` | Reconnect decision and blocked-flag handling. |

## Write path semantics

- `AlLruCache::tryAcquire(extent)` returns immediately with
  `AlStatus::Starved` when every slot is pinned by in-flight I/O;
  `acquire(extent)` blocks on a condition variable instead.
- A cache hit only bumps the refcount/LRU position and writes nothing.
- A miss evicts the oldest unpinned slot. The swap transaction (incoming
  extent, outgoing extent or `kInvalidExtent`) is appended and flushed
  before any in-memory cache state changes, so a crash can never expose an
  extent that was not durable in the AL.
- `release(extent)` drops one reference; entries with `refcnt > 0` are
  never evictable.

## Crash recovery

`AlTransactionLog::recover()` scans every ring slot, rejects records with a
bad magic/version/CRC32C, validates the ring position and sequence window,
sorts by sequence and replays slot swaps in order. The deduplicated active
extent set is marked into the out-of-sync bitmap via
`AlLruCache::recoverAndMark(bitmap)`: each recovered 4 MiB extent marks
exactly its 1024 4 KiB blocks dirty, conservatively covering every write
that could have been in flight at crash time.

## Reconnect UUID protocol

`evaluateReconnect(local, peer)` distinguishes:

- `None` — equal current UUID and both bitmaps clean.
- `IncrementalSync` — one side is exactly one generation ahead (its current
  UUID is the peer's bitmap UUID), direction forward or reverse.
- `FullSync` — shared history but no usable bitmap relationship.
- `SplitBrain` (blocked) — dual-primary divergence, both sides dirty on the
  same current UUID, or no common generation at all.

## Build & test

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The test binary accepts a substring filter, e.g.
`./build/tests/drbdal_tests split_brain`.

## Minimal embedding example

```cpp
#include "drbdal/al_cache.hpp"
#include "drbdal/bitmap.hpp"
#include "drbdal/storage.hpp"

using namespace drbdal;

auto file = FileAlStorage::create("/var/lib/engine/al.log", /*ring=*/64);
auto storage = std::make_shared<FileAlStorage>(std::move(file));
auto log = std::make_shared<AlTransactionLog>(storage, /*ring=*/64);
log->initialize();
AlLruCache al(/*al_extents=*/32, log);

AcquireResult got = al.tryAcquire(extentOfByte(offset));
if (got.status == AlStatus::Starved) {
    return EAGAIN;  // all active extents are busy; retry or queue
}
issueWriteToDevice(offset, length);
al.release(extentOfByte(offset));

// After a restart:
OutOfSyncBitmap oos(totalDeviceBlocks);
log->open();
al.recoverAndMark(oos);  // all crash-time hot extents marked for resync
```
