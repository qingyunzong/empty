# segdir — crash-safe persistent segment directory (C++20)

An embeddable, header-light static library that manages the on-disk
*directory* of an inverted index: which immutable segments are live, each
segment's deletion bitmap, and the atomic replacement of segments by merges.
It is deliberately agnostic to the segment data format — the search engine
keeps owning postings, doc values, etc.; `segdir` owns the metadata that makes
their set crash-consistent and concurrency-safe.

## Guarantees

- **No deleted-document resurrection.** Every deletion is a WAL record and is
  reflected in the in-memory atomic bitmap before the call returns. Recovery
  replays deletions before the segment can be observed.
- **No old/new segment double visibility.** A merge is a single MERGE record:
  the old ids are removed and the new id installed at one linearization point.
  Recovery applies the whole record or none of it, so a crash during a merge
  never leaves both generations live (no duplicate recall).
- **No dangling segments / directory corruption.** Segment data files are
  `fsync`ed before the publishing record is appended; manifests are written via
  temp-file + atomic `rename` + directory `fsync`; torn WAL tails are detected
  by CRC and truncated; garbage collection only removes files unreachable from
  the newest two manifests and the live set.
- **Zero-race concurrency.** One `std::shared_mutex` linearizes all structural
  and durable mutations; search threads take only a shared lock and read
  lock-free atomic bitmap words. Segment state is held by `shared_ptr`, so a
  snapshot stays valid even while a concurrent merge retires the segment.

## On-disk layout

All files live in one directory with flat, sortable names:

- `wal-<20-digit-seq>` — append-only numbered write-ahead logs. Each frame is
  `header(magic, len, crc32c) + payload`. A torn tail (partial write, bad CRC)
  is discarded on open and truncated so the active generation stays appendable.
- `manifest-<20-digit-gen>` — periodic point-in-time snapshots of the entire
  directory (segments, full bitmaps, next id, next LSN, base WAL sequence),
  CRC-protected and atomically renamed. The newest valid manifest wins; an
  invalid one is ignored in favor of the retained previous generation.
- `seg-<id>_<suffix>` — engine-owned segment data files, eligible for GC.
- `*.tmp` — incomplete atomic writes, removed on open.

### Recovery sequence

1. Delete leftover `*.tmp` files.
2. Load the newest valid manifest (if any).
3. Repair (truncate) torn tails on every WAL file.
4. Replay WAL generations at or after the manifest's base sequence. Records
   are idempotent: registers of an existing id are no-ops, merges erase-and-
   insert, deletions OR into the bitmap.
5. Open the highest WAL generation for appending.

The ordering invariant is *data file durable → manifest/WAL record durable*.
A segment therefore never becomes visible without all its files on disk.

### Checkpoints and garbage collection

When the active WAL exceeds `wal_rotate_bytes` (or on explicit `checkpoint()`),
the library rotates the WAL, writes a fresh manifest that supersedes all older
WAL generations, then deletes files no longer reachable from the newest two
manifests, the live segments, or retained WAL files. A crash at any step leaves
a valid older manifest + WAL prefix that reconstructs the same logical state.

## Durability model

- By default `registerSegment`, `mergeSegments` and `allocateSegmentId`
  `fsync` the WAL before returning (strong per-call durability). Deletions are
  buffered and made durable by the background group-commit thread (default
  10 ms window) or an explicit `flush()`.
- Set `Options::batch_structural_writes = true` to route structural writes
  through group commit as well, trading the per-call `fsync` for a bounded
  loss window in exchange for much higher registration throughput.
- Disabling any `sync_*` option keeps the crash-safe *code path* but removes
  the disk barrier; use only for ephemeral indexes or benchmarks.

## Performance (single core, cpu0 pinned)

Measured by `bench/bench` in this environment. The hot metadata operations
comfortably exceed the 800k ops/s single-core target:

| operation                  | no-sync fast path | durable (fsync group commit) |
|----------------------------|-------------------|------------------------------|
| `deleteDocument`           | ~1.9–2.2M ops/s   | ~0.8–1.1M ops/s              |
| `snapshot` acquire         | ~13–17M ops/s     | ~11M ops/s                   |
| `allocateSegmentId`        | ~1.1M ops/s       | fsync-bound per call         |

Segment *registration* additionally persists the segment's data files, so its
throughput is bounded by the storage's `fsync` rate (~270 fsync/s in this
sandbox), not by metadata processing. With `batch_structural_writes` the
metadata portion of registration runs at the same lock/WAL speed as deletes.

## Integration

```cpp
#include "segdir/segdir.hpp"

segdir::Options opts;                 // defaults: group commit on, fsync on
std::error_code ec;
auto dir = segdir::SegmentDirectory::open("/var/lib/index", opts, ec);

uint64_t id = dir->allocateSegmentId();
// ... write seg-<id>_postings etc. through dir->segmentFilePath(id, ...)
segdir::SegmentInfo info;
info.id = id;
info.name = "seg";
info.doc_count = doc_count;
info.files = {"seg-" + std::to_string(id) + "_postings"};
dir->registerSegment(info);           // fsyncs files, then publishes

dir->deleteDocument(id, 42);          // visible immediately, durable on flush

auto snap = dir->snapshot();          // lock-free-ish consistent view
for (const auto& seg : snap->segments())
    if (!seg.isDeleted(doc)) { /* search seg.id() */ }

// Background merge: atomic swap, old segments retired in one record.
uint64_t merged = dir->allocateSegmentId();
// ... write merged segment files ...
uint64_t old[] = {a, b};
dir->mergeSegments(old, merged_info);
```

## Building and testing

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/bench/bench            # no-sync fast path
./build/bench/bench durable    # fsync group-commit path
```

Tests cover basic lifecycle, reopen-bitmap persistence, merge atomicity,
torn-WAL repair, corrupt-manifest fallback, multi-threaded register/delete/
merge races, and a real `fork` + `SIGKILL` recovery torture test.

## Source layout

- `include/segdir/segdir.hpp` — public API.
- `src/directory.cpp` — engine: locking, WAL linearization, merge, checkpoint.
- `src/wal.{hpp,cpp}` — framed CRC WAL, replay, torn-tail repair, rotation.
- `src/manifest.{hpp,cpp}` — snapshot encoding, validation, atomic write.
- `src/util.cpp` — CRC32C (SSE4.2 accelerated when available), fs helpers,
  atomic deletion bitmap.
- `tests/`, `bench/` — correctness suite and single-core benchmark.
