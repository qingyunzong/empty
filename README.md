# reliable_log

`reliable_log` is a C++20, multi-file, durable append-only log intended to be
linked directly into a local high-reliability log service.

The logical byte stream is striped across `N` data files plus one XOR parity
file.  With the default `N = 8`, a full stripe writes 9/8 = 112.5% of the user
bytes, leaving headroom under the required 25% write-overhead budget.  Any one
shard file may be deleted, truncated, overwritten with garbage, or silently
bit-flipped; committed records are reconstructed from the remaining shards and
the damaged shard is repaired online.

## Guarantees

- **Concurrent use:** `Append` is serialized but callable from many threads;
  `Read`/`ReadRecord` use a shared lock and can run concurrently.
- **Single-shard fault tolerance:** one complete data-shard or parity-shard
  loss is recoverable.  XOR parity restores a missing data chunk; data shards
  regenerate a missing parity chunk.
- **Online repair:** when a read touches a segment, every frame in that
  segment is CRC-checked.  A bad or missing frame is reconstructed and written
  back before the read returns correct bytes.
- **Torn-tail safety:** commit metadata is replicated in every shard using two
  alternating generation slots.  A crash before commit discards the
  uncommitted tail; a crash during commit keeps either the old or the new
  generation.  The committed size always ends on a record boundary.
- **Silent corruption detection:** each stripe frame has a header CRC and a
  payload CRC32C.  Record headers also carry their own CRC.  CRC32C uses the
  SSE4.2 hardware instruction when available.

## On-disk format

Files in the log directory:

```
shard-00.log ... shard-07.log   data shards
shard-parity.log                XOR parity shard
```

Each shard starts with two 4 KiB superblock slots.  The superblock records the
generation, committed payload/frame end, segment count, and geometry.  A new
commit writes the next generation into one slot; the other slot retains the
previous commit until the next one.

Data is written in **segments**.  A segment contains up to
`data_shards * stripe_bytes` logical bytes.  Each segment is partitioned into
`N` balanced contiguous slices (at most `stripe_bytes` each), so even a short
segment pays only about `1/N` parity bytes.  The parity shard stores the XOR of
those slices, padded to the longest slice.  Every slice is a frame with:

```
magic | version | segment index | logical offset | segment length |
shard index | data shard count | chunk length | payload CRC32C | header CRC
```

The logical stream inside those segments is a sequence of records:

```
record header (64 B, header CRC) | payload
```

`Append` returns the payload byte offset, so offsets are stable across reopen.
`Read(offset, length)` treats payloads as one concatenated byte stream;
`ReadRecord(offset)` returns one record whose payload starts at `offset`.

## Durability model

- `Append` buffers/frames records and may flush complete segments, but a record
  is authoritative only after `Sync()` (or `AppendAndSync()`).
- `Sync()` writes all remaining data, `fdatasync`s data shards, then writes the
  new replicated superblock generation and `fdatasync`s it.  Data is durable
  before commit metadata becomes durable.
- A process crash before `Sync()` loses only the uncommitted tail.  On reopen,
  physical bytes beyond the committed generation are truncated.
- Set `Options::sync_on_append = true` if every `Append` must commit before it
  returns.
- Clean destruction performs a best-effort `Sync()`; abrupt process death does
  not.

## API example

```cpp
#include "reliable_log.h"

hrelog::Options opt;
opt.directory = "/var/lib/my-log";

hrelog::Log log(opt);

const std::uint64_t off = log.Append("hello");
log.Sync();

auto bytes = log.ReadRecord(off);   // "hello"
```

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
TMPDIR="$PWD/build/tmp" ctest --test-dir build --output-on-failure
```

The test suite covers:

- append/read/reopen and offsets,
- concurrent appenders,
- records spanning many segments,
- deletion of every data shard and of the parity shard,
- bit flips in data, parity, record headers, segment headers, and superblocks,
- truncated and garbage-overwritten shard files,
- uncommitted/torn tails and a real process crash (`fork` + `_exit`),
- shard loss detected while the log is already open.

## Throughput benchmark

```sh
TMPDIR="$PWD/build/tmp" ./build/reliable_log_bench --mb=256 --max-overhead=0.25
```

The benchmark reports three numbers:

- raw single-file append (`single_replica_MiBps`),
- a single-replica append log with the same record framing and buffering
  (`single_replica_log_MiBps`),
- this library (`reliable_log_MiBps`).

The `--max-overhead` check compares against the single-replica append log,
which isolates the cost of parity and recovery.  With the default 8+1 geometry
the parity data overhead is 12.5%; shard writes and fsyncs are issued
concurrently so the durable sequential-write path stays within the 25% budget
on typical local storage.  Exact MiB/s numbers depend on the filesystem and
writeback behavior; use `--no-fsync` to measure only the buffered path.

## Tuning

`Options::data_shards` controls parity overhead (`1/N`).  More shards reduce
parity bytes but increase file count and per-segment coordination.  The
default `8 + 1` shards and 1 MiB stripe is a balanced choice for local disks.
`Options::segment_cache_bytes` bounds the decoded-segment cache used by reads.
