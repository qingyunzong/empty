// Package segmentpool implements a crash-safe, pre-warmed write-ahead segment
// pool.
//
// The package is built around three invariants:
//
//  1. Pool files and log files live in different namespaces. Spare files live
//     in <root>/.pool and carry an explicit warming or ready state label.
//     Published segments live in <root>/segments and are the only files the
//     startup scanner treats as log segments.
//
//  2. A ready spare is fully allocated, zeroed, stamped with a valid epoch
//     header and fsynced before it can be used. A rollover therefore only
//     performs an atomic rename and swaps an already-open file descriptor; it
//     never creates, truncates, zero-fills or fsyncs a file on the hot path.
//
//  3. A segment is a valid empty tail only when its on-disk header has the
//     segment magic, a matching sequence number and a valid header checksum.
//     A blank pre-allocated file, a stranded pool header, a zero-length file
//     and a torn header are never interpreted as an empty tail. Recovery
//     removes blank files and moves other unprovable leftovers to quarantine,
//     then continues startup.
//
// Recovery is deliberately non-fatal for damaged or orphaned pool artifacts.
// Open only fails when the root cannot be locked or when no usable active
// segment and no writable directory can be established.
package segmentpool
