package logstream

import (
	"fmt"
	"sync"
	"time"
)

// ErrStreamNotFound is returned when an operation names an unknown fingerprint.
var ErrStreamNotFound = fmt.Errorf("logstream: stream not found")

// Engine is the importable log aggregation facade. It maintains fingerprinted
// streams, enforces global byte quota, schedules cuts, and builds merge
// iterators across active heads and sealed chunks.
type Engine struct {
	cfg Config

	streamsMu sync.RWMutex
	streams   map[uint64]*Stream

	quotaMu       sync.Mutex
	totalRawBytes int64
	totalLines    int64
}

// NewEngine creates an engine and normalizes configuration defaults.
func NewEngine(cfg Config) (*Engine, error) {
	normalized, err := cfg.normalized()
	if err != nil {
		return nil, err
	}
	return &Engine{
		cfg:     normalized,
		streams: make(map[uint64]*Stream),
	}, nil
}

// Config returns the normalized configuration copy.
func (e *Engine) Config() Config { return e.cfg }

// Stream returns the stream for labels, creating it on first use. The labels
// are copied and the fingerprint is the canonical deterministic hash.
func (e *Engine) Stream(labels Labels) (*Stream, error) {
	fingerprint := FingerprintLabels(labels)

	e.streamsMu.Lock()
	defer e.streamsMu.Unlock()
	if stream, ok := e.streams[fingerprint]; ok {
		return stream, nil
	}
	if e.cfg.MaxStreams > 0 && len(e.streams) >= e.cfg.MaxStreams {
		return nil, fmt.Errorf("%w: limit=%d", ErrTooManyStreams, e.cfg.MaxStreams)
	}
	stream := NewStream(fingerprint, labels, e.cfg)
	e.streams[fingerprint] = stream
	return stream, nil
}

// StreamByFingerprint returns an existing stream.
func (e *Engine) StreamByFingerprint(fingerprint uint64) (*Stream, error) {
	e.streamsMu.RLock()
	defer e.streamsMu.RUnlock()
	stream, ok := e.streams[fingerprint]
	if !ok {
		return nil, fmt.Errorf("%w: fingerprint=%016x", ErrStreamNotFound, fingerprint)
	}
	return stream, nil
}

// Append routes one entry to the stream identified by labels. It enforces the
// engine-wide raw byte quota before delegating ordering, rate, buffering, and
// automatic cuts to the stream state machine.
func (e *Engine) Append(labels Labels, entry Entry) (*AppendResult, error) {
	stream, err := e.Stream(labels)
	if err != nil {
		return nil, err
	}

	size := entry.rawBytes()
	if err := e.reserveBytes(size); err != nil {
		return nil, err
	}

	result, err := stream.append(entry, e.cfg.now())
	if err != nil && (result == nil || !result.Accepted) {
		e.releaseBytes(size)
	}
	if result != nil && result.Accepted {
		e.addAcceptedLine()
	}
	return result, err
}

// Tick evaluates idle and time-based cut conditions using the configured clock.
// Size and span cuts are normally applied immediately after writes; Tick is
// also the deterministic scheduler hook for idle timeouts.
func (e *Engine) Tick() ([]*Chunk, error) {
	return e.Evaluate(e.cfg.now())
}

// Evaluate evaluates cut conditions at an explicit wall time.
func (e *Engine) Evaluate(now time.Time) ([]*Chunk, error) {
	e.streamsMu.RLock()
	streams := make([]*Stream, 0, len(e.streams))
	for _, stream := range e.streams {
		streams = append(streams, stream)
	}
	e.streamsMu.RUnlock()

	cuts := make([]*Chunk, 0)
	for _, stream := range streams {
		chunk, changed, err := stream.Evaluate(now)
		if err != nil {
			return cuts, err
		}
		if changed {
			cuts = append(cuts, chunk)
		}
	}
	return cuts, nil
}

// CutStream manually cuts one label set's active head.
func (e *Engine) CutStream(labels Labels) (*Chunk, error) {
	stream, err := e.StreamByFingerprint(FingerprintLabels(labels))
	if err != nil {
		return nil, err
	}
	return stream.Cut()
}

// CutAll manually cuts every non-empty active head and returns the chunks.
func (e *Engine) CutAll() ([]*Chunk, error) {
	e.streamsMu.RLock()
	streams := make([]*Stream, 0, len(e.streams))
	for _, stream := range e.streams {
		streams = append(streams, stream)
	}
	e.streamsMu.RUnlock()

	cuts := make([]*Chunk, 0)
	for _, stream := range streams {
		if stream.HeadStats().LineCount == 0 {
			continue
		}
		chunk, err := stream.Cut()
		if err != nil {
			return cuts, err
		}
		cuts = append(cuts, chunk)
	}
	return cuts, nil
}

// StreamCount returns the number of known fingerprints.
func (e *Engine) StreamCount() int {
	e.streamsMu.RLock()
	defer e.streamsMu.RUnlock()
	return len(e.streams)
}

// Usage returns accepted raw bytes and line count.
func (e *Engine) Usage() (rawBytes int64, lines int64) {
	e.quotaMu.Lock()
	defer e.quotaMu.Unlock()
	return e.totalRawBytes, e.totalLines
}

func (e *Engine) reserveBytes(size int64) error {
	e.quotaMu.Lock()
	defer e.quotaMu.Unlock()
	if e.cfg.MaxTotalBytes > 0 && e.totalRawBytes+size > e.cfg.MaxTotalBytes {
		return fmt.Errorf("%w: used=%d requested=%d limit=%d",
			ErrQuotaExceeded, e.totalRawBytes, size, e.cfg.MaxTotalBytes)
	}
	e.totalRawBytes += size
	return nil
}

func (e *Engine) releaseBytes(size int64) {
	e.quotaMu.Lock()
	defer e.quotaMu.Unlock()
	e.totalRawBytes -= size
	if e.totalRawBytes < 0 {
		e.totalRawBytes = 0
	}
}

func (e *Engine) addAcceptedLine() {
	e.quotaMu.Lock()
	e.totalLines++
	e.quotaMu.Unlock()
}

func (e *Engine) matchingStreams(opts QueryOptions) []*Stream {
	e.streamsMu.RLock()
	defer e.streamsMu.RUnlock()

	streams := make([]*Stream, 0, len(e.streams))
	for _, stream := range e.streams {
		if !opts.matchesLabels(stream.Labels()) {
			continue
		}
		streams = append(streams, stream)
	}
	return streams
}
