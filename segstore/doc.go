// Package segstore implements a crash-safe segment store with versioned
// manifest tracking, deferred (barrier-protected) segment erasure and
// startup orphan reconciliation.
//
// # Crash-safety protocol
//
// Segment creation:
//  1. A "seg-create" event is appended and fsynced to the hot log (WAL).
//  2. Segment bytes are written to a seg-<id>.tmp file, fsynced, then
//     atomically renamed to seg-<id>.data followed by a directory fsync.
//  3. A new, monotonically versioned manifest referencing the segment is
//     written atomically (temp file + fsync + rename + directory fsync)
//     and the CURRENT pointer is updated the same way.
//  4. Only after the manifest commit is durable does CreateSegment return
//     successfully and the segment become visible to new views.
//
// Segment eviction is protected by two independent barriers:
//   - Manifest commit barrier: the file may only enter the erasure queue
//     after a manifest version that no longer references it has been made
//     durable. A crash before that point leaves the old manifest (and the
//     file) intact, so a recovered manifest can never reference a missing
//     file.
//   - Active view barrier: a file queued for erasure is physically removed
//     only once every pinned view/handle has been released. Readers can
//     therefore never observe a missing file.
//
// Startup reconciliation never deletes destructively on doubt. A data file
// is removed only when it is absent from both the effective manifest (the
// CURRENT target, or the highest valid versioned manifest when CURRENT is
// damaged) and the hot log's live set (creates minus evicts). Half-finished
// *.tmp files and unreferenced *.data files are reclaimed; everything
// referenced is retained, and hot-log-only files are re-adopted into a
// fresh manifest version.
package segstore
