// Package diskbuffer implements an importable, pure-standard-library segmented
// disk buffer for logs and metrics pipelines.
//
// Events are appended as length-prefixed binary frames with monotonic record
// IDs and CRC32C checksums. Data is split into bounded files named
// buffer-data-<id>.dat, and two checksummed ledger pages
// buffer-ledger-0.ledger and buffer-ledger-1.ledger are switched atomically.
//
// Consumers claim batches with ReadBatch and explicitly acknowledge IDs with
// Ack or AckIDs. Acks may arrive out of order; the contiguous acked watermark
// is persisted only when the lowest hole is filled, while sparse acknowledged
// intervals are also persisted. Fully acknowledged sealed segments are
// unlinked immediately. On Open, incomplete or CRC-damaged tails are truncated
// and all persisted-but-unacked records are replayed.
package diskbuffer
