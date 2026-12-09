// Package segreg implements the physical segment lifecycle manager for a
// persistent ordered store.
//
// Long running read-only range iterators may outlive several background level
// merges. Three cooperating mechanisms make that safe without leaking disk
// space or file descriptors:
//
//   - Atomic version views with generation counting: [Registry.AcquireView]
//     pins every segment visible at a monotonically increasing generation, so
//     readers always hold a stable snapshot even while merges install new
//     generations concurrently.
//   - Deferred physical retirement queue: merged-away segments are removed from
//     the active registry and queued instead of being closed immediately. A
//     segment is closed and unlinked only after every view that could observe
//     it has been released (reference count zero) and the global view
//     low-water mark has advanced past its retirement generation.
//   - Restart orphan reconciliation: a manifest records live segments and a
//     write-ahead journal records pending deletions. On open, the directory is
//     scanned and reconciled against both, so segments orphaned by a crash are
//     reclaimed while missing live segments are reported.
package segreg
