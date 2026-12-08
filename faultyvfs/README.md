# Faulty VFS — fault-injecting virtual file system

`faultyvfs` is an in-memory VFS plus a persistence-invariant engine for
storage-engine crash-safety testing. It models the weak durability semantics
of real operating systems and storage devices instead of assuming clean
shutdowns or ideal truncation.

## Modeled failure semantics

- **Dirty block cache.** Writes stay in a per-file page cache until
  `File.Sync` (fsync). Every block retains every historical write version, so
  a crash can persist an older version while a newer write is lost.
- **Directory entry durability.** `Create`, `Mkdir`, `Rename` and `Remove`
  only become durable after `VFS.SyncDir` (fsync of the parent directory).
  Without it, a crash may drop a new file, resurrect a removed one, or revert
  a rename. Cross-directory renames are tracked as independent pending ops on
  both parents, including half-applied states.
- **Torn sector writes.** A single in-flight sector may be half persisted:
  `torn` leaves the unwritten half zero, `torn-old` leaves prior contents.
- **Weak ordering.** Independent dirty blocks persist in arbitrary order and
  arbitrary subsets; file-size metadata may lag the data blocks, producing
  zero tails or truncation.

## Crash images

`VFS.Crash` snapshots the live state under a read lock and produces a set of
legal `CrashImage`s. The five deterministic modes are `clean`, `full`,
`reorder`, `torn` and `torn-old`; `CrashOptions.ExtraRandom` adds seeded
randomized combinations. Each image records per-block `BlockFate` provenance
and per-directory `DirFate`, and `CrashReport.Locate` returns the exact
unsynchronized journal operations behind any observed failure.

Images use sparse block views that share buffers with live state and only
materialize contiguous bytes through `Read`/`ReadAt`, keeping 1000 crash
simulations comfortably under 200 ms.

## Invariant models

- `LogModel` — CRC-framed WAL: torn tail, checksum, sequence-hole, and
  application-acknowledgement (`Acked`) durability-gap checks.
- `TableModel` — checksum-framed ordered table: strict key ordering, frame
  integrity, and atomic-publish (missing/corrupt table after a rename).
- `ManifestModel` — cross-file invariant that every table referenced by a
  WAL-style manifest exists and is internally valid in the same image.

## Minimal usage

```go
vfs := faultyvfs.New(faultyvfs.Options{})
f, _ := vfs.OpenFile("/wal", faultyvfs.O_CREATE|faultyvfs.O_RDWR)
_, _ = f.Write(faultyvfs.EncodeLogFrame(0, payload))
_ = f.Sync()                  // fsync data
// _ = vfs.SyncDir("/")       // missing: entry can vanish on crash

report := vfs.Crash(faultyvfs.CrashOptions{Seed: 1})
violations := faultyvfs.LogModel{Acked: 1}.CheckAll(report, "/wal")
rootCause := report.Locate("/wal")
```

All state is guarded by an `RWMutex`, so the VFS is safe for concurrent
mutation and crash generation under `go test -race`.
