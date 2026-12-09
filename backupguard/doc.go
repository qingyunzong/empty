// Package backupguard provides coordination primitives for streaming incremental
// backups of an append-only local log.
//
// The package combines three safety mechanisms:
//
//   - A non-blocking, keyed cursor registration lock and retention registry.
//     A backup cursor reports the contiguous sequence and hash anchor that have
//     already been durably copied. Cleanup may remove only segments at or
//     below the minimum confirmed position of all registered cursors.
//   - Segment hashes and checkpoint anchors. Every immutable segment commits a
//     SHA-256 hash over its sequence, previous-segment hash and payload. A
//     checkpoint stores the next sequence and the hash of the last confirmed
//     segment, allowing a reconnecting backup to validate its resume anchor.
//   - A truncation coordinator that snapshots the retention fence while holding
//     the registry read lock for the deletion batch. Cursor registration takes
//     the registry write lock, so a cursor registered before a batch is visible
//     to that batch.
//
// The coordination path is intentionally off the normal append path. Writers
// publish immutable segments in the log store; they never wait for a backup
// cursor or a truncation batch.
package backupguard
