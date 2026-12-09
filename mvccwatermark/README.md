# mvccwatermark

`mvccwatermark` is an importable Go package for multi-version snapshot
isolation in multi-layer storage engines. It provides:

- A lock-free segmented watermark registry for active long and short read views.
- A checksummed, atomically renamed persistent cleanup landmark with fsync.
- A cross-layer tombstone retention decision that prevents old values from
  resurrecting when delete markers are merged or discarded.
- A small in-memory layered MVCC reference store and GC executor used by the
  tests and stress harness.

## Import

```go
import "prescreen.local/ps-d225d7bd90/mvccwatermark"
```

## Core invariant

For a superseded version `v` whose immediate newer version has sequence `next`,
`v` may be removed only when the safe registry watermark satisfies
`watermark >= next`. The registry returns a conservative lower bound of active
snapshot sequences, including a sequence whose registration is being published.

A latest tombstone is never dropped from a higher layer while an older PUT value
remains in an uncovered lower layer unless an equivalent durable tombstone has
already been propagated there. When a compaction reclaims all older history and
the watermark is at or above the tombstone sequence, the tombstone and old
versions may be removed together.

## Crash recovery

`LandmarkStore` writes each landmark to a temp file in the same directory, fsyncs
it, atomically renames it, and fsyncs the directory. `Recover` loads and
validates the last landmark and combines its persisted watermark floor with a
fresh registry. The first recovery sweep is conservative; after the crashed
process's in-memory views are known to be gone, a fresh watermark run converges
the remaining layers.

## Verification

```bash
go test ./...
go test -race ./... -count=2
MVCC_STRESS_DURATION=4s go test -race ./mvccwatermark \
  -run TestHighConcurrencyLongShortTransactionsWithRace -count=1 -v
```

The high-concurrency test runs competing writers, short readers, two held long
snapshots, and periodic GC. Every read is checked against an independent commit
oracle; after shutdown and final GC it asserts that at most one current record
per key remains and that post-GC reads do not resurrect deleted history.
