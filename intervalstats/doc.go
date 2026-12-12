// Package intervalstats provides a crash-safe, MVCC-style persistent
// ordered key space specialized for interval (range) sum statistics.
//
// A Store maps string keys to int64 counters. Every Add produces a new
// monotonically increasing snapshot version. RangeSum answers the exact
// sum of any key interval [lo, hi) as of any historical version that has
// not been discarded by Prune.
//
// Durability is provided by a write-ahead log with per-record CRC32C
// checksums. On Open the log is replayed and any torn or corrupt tail
// (e.g. from a kill -9 mid-write) is truncated, so the recovered state is
// always a consistent prefix of the acknowledged version history: every
// surviving version's interval sums are strictly accurate, and versions
// discarded by Prune stay unreadable across restarts.
//
// All methods are safe for concurrent use by multiple goroutines.
package intervalstats
