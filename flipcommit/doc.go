// Package flipcommit delivers the crash-safe commit substrate for a
// multi-level key-value merge backend.
//
// When background compaction merges old tables into new shards the engine
// must publish two pieces of state atomically from the scheduler's point of
// view: the versioned file manifest (the list of live shard files and their
// key ranges) and the global key-range distribution histogram used for
// balanced splitting. A naive "flip manifest first, update histogram in
// place afterwards" sequence can leave the two views divergent after a
// power loss: the manifest points at the new shards while the histogram
// still describes the old tables, and the range scheduler then creates
// severe skew forever.
//
// This package removes that window with a single write-ahead flip log:
//
//  1. New shard artifacts are staged and published into tables/ with
//     fsynced atomic renames before the commit record is written.
//  2. One checksummed CommitRecord is appended to flip.log and fsynced.
//     The record embeds the full new Manifest (the authoritative live
//     file set plus per-bucket key-point counts), the signed HistDelta and
//     the resulting HistAfter vector, and the list of retired paths.
//     The fsynced log record is the atomic commit point.
//  3. Finalization publishes the immutable manifest file and the MANIFEST
//     pointer by atomic rename, applies the histogram delta incrementally
//     (with replay catch-up and manifest-derived reconciliation), retires
//     old tables and sweeps staging/temp/orphan artifacts.
//
// Every finalization step is idempotent. Open acquires an exclusive flock,
// replays the log, truncates any torn tail frame, completes committed but
// unpublished work and runs orphan cleanup, so a restart after any cut
// point converges to exactly the state of a clean committed merge.
//
// Fault injection is provided by FaultController and the named Cut points;
// the test suite drives a table of every cut in error, simulated-crash,
// torn-log and checksum-corrupt modes, plus concurrent merges under
// `go test -race` and real SIGKILL re-execution tests.
package flipcommit
