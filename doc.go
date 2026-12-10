// Package mvcc implements a concurrent, multi-version, in-memory key/value
// index with long-running consistent snapshots and durable write-ahead-log
// recovery.
//
// The design has three properties that matter under concurrent load:
//
//   - Writers never update a published version in place. A write prepends a
//     new immutable version to a per-key chain while holding a shard lock.
//     Readers can therefore traverse a chain they obtained before the write
//     without seeing a torn node.
//   - A snapshot is identified by a committed sequence number. It observes the
//     newest version whose sequence is not greater than that number. Snapshot
//     creation is coordinated with the reclaimer, so a snapshot can never be
//     created after a version it needs has been reclaimed.
//   - Reclamation keeps exactly the versions required by the currently
//     registered snapshots (their per-key visibility pivots) plus the current
//     head. Long-running snapshots do not pin every intermediate update.
//
// Snapshots are registered when created. Close/Release removes the
// registration. If a caller loses the close notification, a runtime finalizer
// releases the registration when the snapshot becomes unreachable, so a lost
// Close cannot pin old versions forever.
//
// A persistent index opened with Open writes an fsync-able WAL before every
// mutation becomes visible. Checkpoints are written to a temporary file,
// fsynced, and atomically renamed before the WAL is truncated. A crash at any
// point leaves either the previous or the new checkpoint plus a replayable
// WAL, never a partially applied logical state.
package mvcc
