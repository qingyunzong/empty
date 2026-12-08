# deletion — crash-safe deletion bitmap WAL

Import path: `prescreen.local/ps-df82dcd914/deletion`

Append-only write-ahead log of per-row-group deletion bitmaps, with snapshot
version isolation and power-cut-aligned recovery. It exists to stop deleted
rows from resurrecting when concurrent batch deletes, background compaction
and process restarts make bitmap and data-block versions drift apart.

## Guarantees

- **Monotone deletes.** Bits are only ever set (OR), never cleared. A bit set
  once stays set across mutation, checkpoint and restart.
- **Durable before visible.** `Delete`/`DeleteMany`/`DeleteWords` append one
  CRC32-framed record and `fsync` it before updating memory or returning.
- **Snapshot isolation.** `Snapshot()` returns an immutable, point-in-time
  copy. Readers take an `RLock`, never block writers, and never observe a
  half-applied batch.
- **Aligned recovery.** On `Open`, the WAL is replayed up to the last fully
  framed, CRC-valid record. A torn tail is truncated to the boundary; a CRC
  failure inside the file is fatal rather than silently dropping committed
  deletes. Block versions in records must move strictly forward.
- **Atomic checkpoint.** `Checkpoint` writes a CRC-protected snapshot via
  temp-file + fsync + rename + directory fsync, then truncates the WAL under
  the same write lock that guards mutations. A crash at any step leaves either
  the old snapshot+WAL or the new snapshot with a replay-safe WAL.
- **Fault latch.** Any WAL write/sync error poisons the store; further
  mutations return `errStoreFaulted` until reopen, so memory can never diverge
  from the durable log.

## On-disk formats

WAL (`deletion.wal`):

```
header: magic "DBL1" (u32 BE) | version (u32 BE)            // 8 bytes
record: crc32 (u32) | seq (u64) | type (u8) | flag (u8)
        | idLen (u32) | payloadLen (u32) | blockVersion (u64)
        | blockID | payload                                   // 30-byte header
```

Payloads are either a sorted uint32 row-id list or packed little-endian
bitmap words; the writer picks the smaller encoding and the reader handles
both. A checkpoint marker frame shares the snapshot sequence number.

Snapshot (`deletion.snap`): big-endian magic/version, little-endian sequence
and per-block sections (id, block version, bitmap words), CRC32 trailer.

## Fault injection

`Options.OnFault` intercepts `wal-create`, `wal-write`, `wal-sync`,
`snapshot-write`, `snapshot-sync` and `snapshot-rename`. `Options.OpenWAL`
allows a `WALFile` wrapper that simulates partial (torn) appends. Both seams
are exercised by the test suite to prove zero resurrection.

## Performance

A 100,000-row bitmap update (WAL framing + `fsync` on ext4) runs in roughly
7–11 ms on the reference machine, well under the 50 ms budget; see
`BenchmarkDeleteMany100k` and `Test100kDeleteUnder50ms`.
