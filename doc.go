// Package tsrange implements a concurrency-safe, persistent append-only
// storage for monotonic time-series records and efficient time-interval reads.
//
// The log is a sequence of CRC-protected frames. Open scans the log, rebuilds
// a sparse timestamp/offset index, and truncates any torn or corrupt suffix at
// the last complete frame boundary. QueryRange uses the sparse index to read
// only the small group range that can contain the requested interval.
package tsrange
