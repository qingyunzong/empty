// Package eventfabric contains the embeddable event-consistency building blocks.
//
// The outbox package provides a multi-instance lease relay with optimistic
// version takeover, strict per-aggregate ordering, exponential retries, and a
// dead-letter state machine. The projector package provides vector-clock causal
// buffering, explicit dependency gap filling, compressed bitmap/watermark
// deduplication, and durable checkpoint recovery.
package eventfabric
