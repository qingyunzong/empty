// Package doublebuf implements a write-heavy key/value store built on an
// alternating double write-buffer architecture.
//
// The front stage is an actively appended in-memory buffer. Once it reaches a
// size or record threshold (or the flush timer fires) it is sealed and swapped
// for a fresh buffer with an atomic pointer, so reader goroutines never block
// on the switch and never take a writer lock. Sealed buffers form an ordered
// persistence queue drained by a single background flusher, which guarantees
// that batches land on disk in log-sequence-number (LSN) order.
//
// Backpressure is enforced by a memory admission gate with high/low
// watermarks. Writes are charged their exact payload size before being
// admitted; while the gate is above the high watermark producers block until
// the flusher drains the queue below the low watermark, bounding buffered
// memory precisely instead of letting an unbounded queue grow.
//
// Every acknowledged write is durable before Close returns: the flusher
// retries transient disk errors without discarding the intact in-memory
// queue, and a forced shutdown spills every confirmed-but-unflushed batch
// into a pending journal that is replayed (with checksum verification and
// LSN de-duplication) on the next Open.
package doublebuf
