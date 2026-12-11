// Package delayidx implements a durable, concurrent delayed-message index.
//
// Messages are ordered by a hierarchical hashed timing wheel. The wheel uses
// constant-time insertion and cancellation; Advance removes all messages whose
// deadline has been reached. Mutations are appended to a checksummed,
// memory-mapped write-ahead log before they become visible in memory. Torn or
// corrupt log tails are ignored and truncated on recovery, so a partial record
// can never prevent the index from opening.
//
// The durability model is the usual at-least-once model for durable queues:
//
//   - Schedule, Cancel and Ack are linearized by a single writer lock.
//   - Cancel and Ack are written to the WAL before they return.
//   - Advance returns due messages but does not implicitly acknowledge them.
//     A crash before Ack therefore makes an unacknowledged delivery eligible
//     for delivery again. Acked messages never come back.
//   - A message that was cancelled is removed from the WAL state before Cancel
//     returns and therefore cannot be resurrected by recovery.
//   - The exact nanosecond deadline is kept even though the wheel locates
//     entries by tick, so Advance never returns a message early.
//
// SyncModeOS persists records in the operating system page cache. That is
// sufficient for process crashes and SIGKILL. SyncModeAlways (or Sync) also
// performs msync for power-loss durability, at a lower throughput.
package delayidx
