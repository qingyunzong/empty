// Package dedup implements a crash-safe, concurrent event de-duplication
// ledger.
//
// A ledger stores keys together with an absolute expiration time. Allow
// atomically checks whether a key is live and, when it is not, appends a
// durable record before publishing the new key in memory. The check, the
// expiration heap update, and the write-ahead-log ordering for a key are
// serialized, so exactly one concurrent caller can win a key while an
// unexpired entry never becomes visible as absent.
//
// # Durability
//
// WAL records are framed with a length and a CRC-32C. A process or power
// failure can leave a partial final record, but cannot make a short record
// look complete. Recovery verifies every record and truncates the invalid
// tail, preserving the longest valid prefix instead of refusing to start.
// With the default Options.Ack mode, Allow does not report success until the
// record containing it has been written and fsynced. WAL frames are group
// committed, so concurrent writers share one fsync.
//
// # Expiration
//
// Each shard owns a min-heap ordered by the absolute expiration timestamp.
// A key has exactly one heap node, updated in place when its deadline is
// extended. Sweeping pops only nodes whose deadline is at or before the
// supplied time while holding the same shard lock used by Allow, therefore
// it cannot evict a key that is being renewed or checked at that instant.
//
// # Compaction
//
// Compact writes an atomically replaced snapshot and rotates the WAL. A
// snapshot records the WAL sequence it covers. Recovery skips WAL records
// already present in the snapshot, making a crash at any point in the
// compaction sequence safe.
package dedup
