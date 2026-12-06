package logstream

import (
	"errors"
	"time"
)

// Direction controls merge order.
type Direction int

const (
	// Forward returns entries from oldest to newest.
	Forward Direction = iota
	// Backward returns entries from newest to oldest.
	Backward
)

// Uppercase aliases match the FORWARD/BACKWARD terminology in the service
// specification and external query APIs.
const (
	FORWARD  Direction = Forward
	BACKWARD Direction = Backward
)

// String returns the stable textual direction name.
func (d Direction) String() string {
	switch d {
	case Forward:
		return "FORWARD"
	case Backward:
		return "BACKWARD"
	default:
		return "UNKNOWN"
	}
}

func (d Direction) valid() bool {
	return d == Forward || d == Backward
}

// Entry is one log line at an event timestamp.
type Entry struct {
	Timestamp time.Time
	Line      string
}

func (e Entry) normalized() Entry {
	e.Timestamp = e.Timestamp.UTC()
	return e
}

func (e Entry) rawBytes() int64 {
	return int64(len(e.Line))
}

// CutReason records why a Chunk Head was sealed.
type CutReason string

const (
	CutManual CutReason = "manual"
	CutSize   CutReason = "target_compressed_size"
	CutMaxAge CutReason = "max_chunk_age"
	CutIdle   CutReason = "chunk_idle_period"
)

// ChunkStats contains the accounting for a head or sealed chunk.
type ChunkStats struct {
	Start           time.Time
	End             time.Time
	Span            time.Duration
	LineCount       int
	RawBytes        int64
	CompressedBytes int64
}

var (
	// ErrInvalidConfig is returned when configuration is unusable.
	ErrInvalidConfig = errors.New("logstream: invalid configuration")
	// ErrUnknownDirection is returned for an unsupported query direction.
	ErrUnknownDirection = errors.New("logstream: unknown direction")
	// ErrOutOfOrder is returned when a write is farther behind the newest
	// observed timestamp than MaxUnorderedWindow allows.
	ErrOutOfOrder = errors.New("logstream: out-of-order window exceeded")
	// ErrTooOld is returned when a timestamp is before the sealed watermark.
	ErrTooOld = errors.New("logstream: timestamp is older than the flushed watermark")
	// ErrRateLimited is returned by the per-stream byte token bucket.
	ErrRateLimited = errors.New("logstream: stream rate limit exceeded")
	// ErrQuotaExceeded is returned when the engine-wide raw byte quota is full.
	ErrQuotaExceeded = errors.New("logstream: total byte quota exceeded")
	// ErrTooManyStreams is returned when MaxStreams would be exceeded.
	ErrTooManyStreams = errors.New("logstream: too many active streams")
	// ErrEmptyChunk is returned when cutting an empty head.
	ErrEmptyChunk = errors.New("logstream: cannot cut an empty chunk head")
	// ErrChunkClosed is returned when appending to a finalized head.
	ErrChunkClosed = errors.New("logstream: chunk head is closed")
	// ErrObjectStore is wrapped around object storage failures.
	ErrObjectStore = errors.New("logstream: object store failure")
)

// Config tunes write validation, chunk cutting, quotas, and time injection.
//
// NewEngine applies production defaults to zero chunk-size/time thresholds.
// Zero windows, rates, quotas, and stream limits mean disabled/unlimited.
// Deterministic tests should inject Now and set explicit bounded durations.
type Config struct {
	// Now supplies the wall clock used by idle cuts and rate buckets. Nil uses
	// time.Now. Event ordering always uses Entry.Timestamp.
	Now func() time.Time

	// ObjectStore receives immutable compressed chunks. Nil uses an in-memory
	// store.
	ObjectStore ObjectStore

	// MaxUnorderedWindow is the maximum allowed lag behind the newest observed
	// event timestamp. Non-positive disables this lag check; the sealed
	// watermark check remains active.
	MaxUnorderedWindow time.Duration

	// MaxChunkCompressedBytes cuts a head once its incremental gzip size reaches
	// this target. Zero uses 1 MiB.
	MaxChunkCompressedBytes int64

	// MaxChunkAge cuts a head when End-Start reaches this event-time span. Zero
	// uses one hour.
	MaxChunkAge time.Duration

	// ChunkIdlePeriod cuts a non-empty head after no append for this wall-clock
	// duration. Zero uses five minutes.
	ChunkIdlePeriod time.Duration

	// MaxStreamBytesPerSecond is the sustained raw-line byte rate for one
	// stream. Zero disables the byte rate limiter.
	MaxStreamBytesPerSecond int64

	// MaxStreamLinesPerSecond is the sustained line rate for one stream. Zero
	// disables the line rate limiter.
	MaxStreamLinesPerSecond float64

	// MaxTotalBytes is the engine-wide accepted raw-line byte quota. Zero
	// disables the quota.
	MaxTotalBytes int64

	// MaxStreams limits concurrently known fingerprints. Zero disables the
	// limit.
	MaxStreams int
}

func (c Config) normalized() (Config, error) {
	out := c
	if out.Now == nil {
		out.Now = time.Now
	}
	if out.ObjectStore == nil {
		out.ObjectStore = NewMemoryObjectStore()
	}
	if out.MaxChunkCompressedBytes == 0 {
		out.MaxChunkCompressedBytes = 1 << 20
	}
	if out.MaxChunkAge == 0 {
		out.MaxChunkAge = time.Hour
	}
	if out.ChunkIdlePeriod == 0 {
		out.ChunkIdlePeriod = 5 * time.Minute
	}
	if out.MaxUnorderedWindow < 0 || out.MaxChunkCompressedBytes < 0 ||
		out.MaxChunkAge < 0 || out.ChunkIdlePeriod < 0 ||
		out.MaxStreamBytesPerSecond < 0 || out.MaxStreamLinesPerSecond < 0 ||
		out.MaxTotalBytes < 0 || out.MaxStreams < 0 {
		return Config{}, ErrInvalidConfig
	}
	return out, nil
}

func (c Config) now() time.Time {
	if c.Now == nil {
		return time.Now()
	}
	return c.Now()
}
