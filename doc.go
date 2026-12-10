// Package wal implements a dependency-free, fixed-capacity circular write-ahead
// log and crash recovery package.
//
// The on-disk format uses two redundant generation anchors, monotonic wrap
// cycles and sequence numbers, and CRC-protected frames. Recovery follows only
// the contiguous current-generation chain starting at the data region offset
// zero and stops at the first torn, invalid, or older-generation frame. This
// prevents stale records left by earlier wrap cycles from being replayed as
// new operations and prevents torn cross-wrap tails from forming false valid
// ends.
//
// Concurrent Append calls are serialized by the WAL mutex. Call Sync before
// returning from a process or simulating real power loss when every committed
// record must survive stable-storage failure; the default high-throughput path
// performs a single framed write per append without an fsync per record.
package wal
