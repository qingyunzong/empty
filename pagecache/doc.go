// Package pagecache implements a concurrent, crash-safe page cache with
// ordered write-ahead persistence and recovery.
//
// # Problems addressed
//
// A transactional storage engine pinning and releasing in-memory page slots
// while asynchronously flushing dirty pages to a data file typically faces
// three independent correctness hazards:
//
//   - A page still pinned by a worker thread is evicted, so concurrent writes
//     land on different in-memory copies of the same physical page.
//   - Two threads miss on the same page concurrently, each loading its own
//     copy; the copy that is cached last silently overwrites the other's
//     updates (lost update / duplicate in-memory copies).
//   - Dirty pages reach the data file out of WAL order, and a crash in the
//     middle of an overwriting page write leaves a torn half-written page
//     that cannot be distinguished from a valid one.
//
// This package removes all three hazards while keeping the cache-hit path
// lock-sharded and allocation free.
//
// # Design overview
//
// Pinning. Each resident page carries a reference count. Cache.Get increments
// the count before returning a Page; the caller must call Page.Unpin exactly
// once. Per-shard FIFO eviction only considers pages with a zero reference
// count that are clean, so a pinned page and a dirty page can never be removed
// from memory.
//
// Single-flight loading. A miss inserts a "loading" placeholder under the
// shard lock before doing any I/O. Concurrent missers of the same page find
// the placeholder and block on its ready channel, so exactly one load happens
// per physical page and every caller shares the same *Page. A failed load
// removes the placeholder and wakes waiters with the loader's error.
//
// Ordered durability. Every Page update is first appended as a framed record
// to the write-ahead log and the log is fsynced (group-committed) before the
// update returns as durable. A single background flusher drains a global
// min-heap ordered by the order in which pages became dirty, writing data
// pages strictly in WAL order. The data page header embeds the page LSN and a
// checksum, so a torn page is detected at restart and replayed from the WAL.
//
// Recovery. On Open the superblock and data file are validated, the WAL is
// replayed forward (checksummed frames, torn tail discarded), pages newer
// than their on-disk image are re-applied and re-flushed in LSN order, and
// the WAL is only truncated after those pages and the data file are fsynced.
// The post-recovery state is therefore identical to the last fsynced prefix
// of the log.
//
// # Locking and deadlock freedom
//
// Locks form a strict hierarchy that never inverts:
//
//	shards[].mu  >  Page.mu
//
// The flush queue mutex and the WAL mutex are leaf locks taken independently
// (never while holding a shard or page lock beyond the short critical
// sections documented on their helpers), and all I/O, channel waits and fsyncs
// happen without holding shard locks. No lock is ever acquired while waiting
// on another lock in reverse order, so a cyclic wait (deadlock) cannot form.
package pagecache
