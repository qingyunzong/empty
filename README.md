# mini_blobdb

An embeddable, standard-library-only C++17 implementation of RocksDB
BlobDB-style value separation with snapshot-safe garbage collection. Large
values are moved out of the LSM tree into append-only blob files; the LSM
stores compact `BlobIndex` references instead, keeping write amplification
under control during multi-level compaction.

## Building

```sh
cmake -S . -B build
cmake --build build
(cd build && ctest --output-on-failure)
```

The library and tests compile cleanly with
`-Wall -Wextra -Wconversion -Werror` (also verified under `-Wpedantic` and
AddressSanitizer/UBSan). There are no third-party dependencies.

## Public API

Everything lives in `include/mini_blobdb/blobdb.hpp`, namespace
`mini_blobdb`.

- `BlobIndex` — the compact LSM record, with a versioned little-endian
  `Encode()`/`Decode()` wire format.
- `BlobDB` — append-only blob storage, transactional garbage ledger, GC
  candidate selection, forward rewriting and snapshot-aware file eviction.
- `KVEngine` — a minimal versioned LSM stand-in that owns a `BlobDB`,
  implements `BlobFilePinner`, and drives compaction accounting plus
  automatic garbage collection.
- `Snapshot` — RAII read-snapshot handle.

## Blob file format

All integers are fixed-width little-endian.

```
Header (32 bytes): magic | version | file_number | reserved
Record*:           magic | payload_len | key_len | expiration |
                   compression | crc32 | key | payload
EOF marker (12 B): eof_magic | record_count
```

- The record-level CRC32 (IEEE 802.3, table-driven in `crc32.cpp`) covers the
  framing metadata, key and payload. Reads recompute and reject mismatches.
- Payloads may be stored uncompressed or with the built-in LZ77 codec
  (`compression.cpp`); the stored compression flag is carried both in the
  record header and in the `BlobIndex`.
- A sealed file always ends with an EOF marker, so truncation or a torn tail
  is surfaced as `StatusCode::kCorruption` rather than silently accepted.

## BlobIndex shapes

- `kInline` / `kInlineTTL` — values at or below `min_blob_size` stay in the
  LSM; the TTL variant carries an absolute expiration timestamp.
- `kBlob` — external reference with `blob_file_number`, `offset`, `size`,
  record CRC, compression and an optional expiration.
- `kDeletion` — tombstone, optionally expiring.

## Garbage ledger and compaction

`KVEngine::Compact()` rewrites the versioned map. Every superseded or
expired external version contributes its `blob_file_number`, count and
stored bytes to a staged transaction (`BeginGarbageTransaction` /
`AddGarbage` / `CommitGarbage`). A simulated or real failure calls
`RollbackGarbage()`, discarding the staged deltas so the committed ledger and
the version map are never left inconsistent. Snapshot-visible historical
versions are retained for reads but still counted as file-level garbage;
their physical files are protected by the pinner.

## Snapshot-safe GC

`PickGCCandidates()` orders files oldest-first and selects:

- files whose garbage ratio meets `garbage_collection_force_threshold`; and
- the oldest files whose cumulative size stays within
  `garbage_collection_age_cutoff` of total blob bytes.

`RewriteBlobFile()` forward-rewrites live, non-expired records into new blob
files and updates the matching LSM pointers through a relocator callback.
Pointers that any live snapshot can resolve are never relocated. When a
source file is still pinned by a snapshot it is retained and marked pending;
`ReleaseSnapshot()` re-evaluates pending deletions and physically removes the
file only once the last referencing snapshot is gone.

## Test coverage

The 28 tests under `tests/` cover the four required scenarios and more:

- large-value separation round trips (inline threshold, multi-MiB rollover,
  compressed and incompressible payloads, TTL, tombstones);
- snapshot survival preventing premature deletion of an overwritten blob
  file, including multiple snapshots and RAII/move semantics;
- accurate garbage accounting, compaction-failure rollback, force/age
  threshold selection, automatic recompaction and pointer relocation;
- truncated/blob-bit-flip/missing-file corruption interception via header,
  framing and record CRC checks.
