// Package taskstate is a crash-consistent, concurrency-safe task state store
// for a single scheduler process.
//
// The store keeps an in-memory state machine and appends every state change to
// a checksummed write-ahead log (WAL). State changes are applied while holding
// one mutex, so claims, renewals and commits are linearizable. The WAL writer
// groups records into batches, allowing many concurrent operations to share a
// single fsync when DurabilityStrict is used.
//
// A lease is a fencing token: a claim increments a globally unique token, and
// renew/commit/fail operations must present both the owner and that token.
// Expired leases can be reclaimed, while a late operation from the old owner is
// rejected. Completed, failed and cancelled tasks are terminal and can never be
// claimed again.
//
// On startup, records are replayed in order. A short or checksum-invalid tail
// record is discarded and the file is truncated to the last valid boundary;
// this handles a process or machine dying in the middle of an append.
//
// Only one Store may own a WAL at a time. Open takes a non-blocking advisory
// lock on the WAL file.
package taskstate
