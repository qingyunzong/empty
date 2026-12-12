// Package segmentdir implements a crash-safe persistent directory of immutable
// key-ranged segments for an embedded columnar storage engine.
//
// The directory solves three hard problems that arise when many goroutines
// register immutable segments, atomically commit merge/replacement batches and
// lazily reclaim obsolete segments that may still be referenced by snapshots:
//
//   - Zero-race concurrency: readers never block writers. A snapshot pins every
//     segment it observes through an atomic reference count, so an obsolete
//     segment can never be reclaimed while a snapshot still references it.
//   - Atomic multi-segment commits: a commit that adds several merged segments
//     and removes several old segments is persisted as a single journal record
//     and applied as one state transition. Key-range overlap is validated
//     against the resulting active set before anything is persisted, so the
//     active segments always form a pairwise disjoint key space.
//   - Crash-safe persistence: every state transition is appended to a
//     checksummed manifest journal using length-framed records. A crash can
//     only leave a torn tail; on open the journal is replayed up to the last
//     intact record and the torn tail is truncated, so the recovered active
//     segment set is exactly the set implied by the durable prefix.
//
// # Durability modes
//
// By default journal records are written immediately and fsynced by a
// background syncer (see Config.SyncInterval). This keeps the hot path free of
// fsync syscalls while guaranteeing that a process kill (SIGKILL, panic, OOM)
// never corrupts or partially applies a record: everything already in the page
// cache survives, and any un-fsynced torn tail is discarded on restart. Set
// Config.SyncAlways to fsync every record, which additionally survives power
// loss at the cost of per-operation fsync latency.
package segmentdir
