package logstream

import (
	"fmt"
	"math"
	"sync"
	"time"
)

// AppendResult describes one accepted write and any cuts performed while
// processing it.
type AppendResult struct {
	Fingerprint uint64
	Accepted    bool
	Cuts        []*Chunk
	Head        ChunkStats
	ChunkCount  int
}

// Cut returns the last chunk cut during the append, or nil.
func (r *AppendResult) Cut() *Chunk {
	if r == nil || len(r.Cuts) == 0 {
		return nil
	}
	return r.Cuts[len(r.Cuts)-1]
}

// StreamStats is a concurrency-safe snapshot of one stream's accounting.
type StreamStats struct {
	Fingerprint           uint64
	ActiveLines           int
	ActiveRawBytes        int64
	ActiveCompressedBytes int64
	ChunkCount            int
	SealedLines           int
	SealedRawBytes        int64
	SealedCompressedBytes int64
	Watermark             time.Time
	NewestTimestamp       time.Time
}

// Stream owns one fingerprinted label set, its active head, and its sealed
// chunks. All mutable methods are safe for concurrent use.
type Stream struct {
	mu sync.Mutex

	fingerprint uint64
	labels      Labels
	cfg         Config

	head   *ChunkHead
	chunks []*Chunk

	maxSeen          time.Time
	flushedWatermark time.Time
	cutSequence      int

	byteTokens      float64
	byteRateUpdated time.Time
	lineTokens      float64
	lineRateUpdated time.Time
}

// NewStream creates a stream. The fingerprint should normally be
// FingerprintLabels(labels).
func NewStream(fingerprint uint64, labels Labels, cfg Config) *Stream {
	normalized, err := cfg.normalized()
	if err != nil {
		normalized = cfg
	}
	clonedLabels := cloneLabels(labels)
	now := normalized.now()
	return &Stream{
		fingerprint: fingerprint,
		labels:      clonedLabels,
		cfg:         normalized,
		head:        newChunkHead(fingerprint, clonedLabels, now),
	}
}

// Append validates and buffers one entry using the configured clock.
func (s *Stream) Append(entry Entry) (*AppendResult, error) {
	return s.append(entry, s.cfg.now())
}

func (s *Stream) append(entry Entry, now time.Time) (*AppendResult, error) {
	s.mu.Lock()
	defer s.mu.Unlock()

	result := &AppendResult{Fingerprint: s.fingerprint}

	// Lazily close an idle head before accepting a write into the new head.
	if cut, changed, err := s.evaluateLocked(now); err != nil {
		return result, err
	} else if changed {
		result.Cuts = append(result.Cuts, cut)
	}

	if err := s.validateLocked(entry); err != nil {
		return result, err
	}
	if err := s.allowRateLocked(entry.rawBytes(), now); err != nil {
		return result, err
	}
	if err := s.head.Append(entry, now); err != nil {
		return result, err
	}

	normalized := entry.normalized()
	if s.maxSeen.IsZero() || normalized.Timestamp.After(s.maxSeen) {
		s.maxSeen = normalized.Timestamp
	}

	result.Accepted = true
	result.Head = s.head.Stats()
	result.ChunkCount = len(s.chunks)

	if reason, due := s.head.Due(now, s.cfg); due {
		cut, err := s.cutLocked(now, reason)
		if err != nil {
			return result, err
		}
		result.Cuts = append(result.Cuts, cut)
		result.Head = s.head.Stats()
		result.ChunkCount = len(s.chunks)
	}
	return result, nil
}

func (s *Stream) validateLocked(entry Entry) error {
	eventTime := entry.normalized().Timestamp
	if !s.flushedWatermark.IsZero() && eventTime.Before(s.flushedWatermark) {
		return fmt.Errorf("%w: event=%s sealed_watermark=%s",
			ErrTooOld, eventTime.Format(time.RFC3339Nano),
			s.flushedWatermark.Format(time.RFC3339Nano))
	}
	if s.cfg.MaxUnorderedWindow > 0 && !s.maxSeen.IsZero() {
		lag := s.maxSeen.Sub(eventTime)
		if lag > s.cfg.MaxUnorderedWindow {
			return fmt.Errorf("%w: lag=%s window=%s event=%s newest=%s",
				ErrOutOfOrder, lag, s.cfg.MaxUnorderedWindow,
				eventTime.Format(time.RFC3339Nano),
				s.maxSeen.Format(time.RFC3339Nano))
		}
	}
	return nil
}

func (s *Stream) allowRateLocked(rawBytes int64, now time.Time) error {
	if rate := s.cfg.MaxStreamBytesPerSecond; rate > 0 {
		if s.byteRateUpdated.IsZero() {
			s.byteRateUpdated = now
			s.byteTokens = float64(rate)
		} else {
			elapsed := now.Sub(s.byteRateUpdated).Seconds()
			if elapsed > 0 {
				s.byteTokens = math.Min(float64(rate), s.byteTokens+elapsed*float64(rate))
				s.byteRateUpdated = now
			}
		}
		if float64(rawBytes) > s.byteTokens {
			return fmt.Errorf("%w: need=%d bytes available=%.2f rate=%d/s",
				ErrRateLimited, rawBytes, s.byteTokens, rate)
		}
		s.byteTokens -= float64(rawBytes)
	}

	if rate := s.cfg.MaxStreamLinesPerSecond; rate > 0 {
		capacity := math.Max(1, rate)
		if s.lineRateUpdated.IsZero() {
			s.lineRateUpdated = now
			s.lineTokens = capacity
		} else {
			elapsed := now.Sub(s.lineRateUpdated).Seconds()
			if elapsed > 0 {
				s.lineTokens = math.Min(capacity, s.lineTokens+elapsed*rate)
				s.lineRateUpdated = now
			}
		}
		if 1 > s.lineTokens {
			return fmt.Errorf("%w: line rate=%.2f/s", ErrRateLimited, rate)
		}
		s.lineTokens--
	}
	return nil
}

// Evaluate cuts the head if any automatic condition is currently due.
func (s *Stream) Evaluate(now time.Time) (*Chunk, bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.evaluateLocked(now)
}

func (s *Stream) evaluateLocked(now time.Time) (*Chunk, bool, error) {
	if s.head == nil || s.head.Len() == 0 {
		return nil, false, nil
	}
	reason, due := s.head.Due(now, s.cfg)
	if !due {
		return nil, false, nil
	}
	chunk, err := s.cutLocked(now, reason)
	if err != nil {
		return nil, false, err
	}
	return chunk, true, nil
}

// Cut manually seals the active head.
func (s *Stream) Cut() (*Chunk, error) {
	return s.CutAt(s.cfg.now(), CutManual)
}

// CutAt seals the active head with the supplied wall time and reason.
func (s *Stream) CutAt(now time.Time, reason CutReason) (*Chunk, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.cutLocked(now, reason)
}

func (s *Stream) cutLocked(now time.Time, reason CutReason) (*Chunk, error) {
	if s.head == nil || s.head.Len() == 0 {
		return nil, ErrEmptyChunk
	}

	sequence := s.cutSequence + 1
	chunk, payload, err := newChunkFromHead(s.head, reason, now, sequence)
	if err != nil {
		return nil, err
	}
	if s.cfg.ObjectStore != nil {
		if err := s.cfg.ObjectStore.PutObject(chunk.ObjectKey, payload); err != nil {
			return nil, fmt.Errorf("%w: put %s: %v", ErrObjectStore, chunk.ObjectKey, err)
		}
	}

	// The object is durable/registered before the in-memory head is swapped.
	// The old compressor is only released after the store write succeeds.
	s.head.discardCompressor()
	s.chunks = append(s.chunks, chunk)
	s.cutSequence = sequence

	if s.flushedWatermark.IsZero() || chunk.Start.Before(s.flushedWatermark) {
		s.flushedWatermark = chunk.Start
	}
	s.head = newChunkHead(s.fingerprint, s.labels, now)
	return chunk, nil
}

// Fingerprint returns the stream fingerprint.
func (s *Stream) Fingerprint() uint64 { return s.fingerprint }

// Labels returns a defensive copy of the stream labels.
func (s *Stream) Labels() Labels {
	s.mu.Lock()
	defer s.mu.Unlock()
	return cloneLabels(s.labels)
}

// HeadEntries returns a sorted copy of active head entries.
func (s *Stream) HeadEntries() []Entry {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.head.Entries()
}

// HeadStats returns active head accounting.
func (s *Stream) HeadStats() ChunkStats {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.head.Stats()
}

// Chunks returns a copy of sealed chunk metadata in cut order.
func (s *Stream) Chunks() []*Chunk {
	s.mu.Lock()
	defer s.mu.Unlock()
	return append([]*Chunk(nil), s.chunks...)
}

// Watermark returns the oldest sealed event timestamp.
func (s *Stream) Watermark() time.Time {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.flushedWatermark
}

// Stats returns a point-in-time accounting snapshot.
func (s *Stream) Stats() StreamStats {
	s.mu.Lock()
	defer s.mu.Unlock()
	stats := StreamStats{
		Fingerprint:     s.fingerprint,
		ChunkCount:      len(s.chunks),
		Watermark:       s.flushedWatermark,
		NewestTimestamp: s.maxSeen,
	}
	if s.head != nil {
		headStats := s.head.Stats()
		stats.ActiveLines = headStats.LineCount
		stats.ActiveRawBytes = headStats.RawBytes
		stats.ActiveCompressedBytes = headStats.CompressedBytes
	}
	for _, chunk := range s.chunks {
		stats.SealedLines += chunk.LineCount
		stats.SealedRawBytes += chunk.RawBytes
		stats.SealedCompressedBytes += chunk.CompressedBytes
	}
	return stats
}
