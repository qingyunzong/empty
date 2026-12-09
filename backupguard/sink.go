package backupguard

import (
	"bytes"
	"context"
	"fmt"
	"sort"
	"sync"
)

// Sink is the destination side of a streaming backup. The production
// implementation writes a verified segment to remote storage; implementations
// must be idempotent by sequence because a connection may fail after a write
// reached the destination but before the checkpoint was advanced.
type Sink interface {
	WriteSegment(ctx context.Context, segment Segment) error
}

// MemorySink is a thread-safe in-memory remote replica and reference Sink.
type MemorySink struct {
	mu       sync.RWMutex
	segments map[uint64]Segment
	writes   int64
}

// NewMemorySink creates an empty remote replica.
func NewMemorySink() *MemorySink {
	return &MemorySink{segments: make(map[uint64]Segment)}
}

// WriteSegment implements Sink with sequence-idempotent upsert semantics.
func (s *MemorySink) WriteSegment(_ context.Context, segment Segment) error {
	if err := segment.Verify(); err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if existing, ok := s.segments[segment.Seq]; ok {
		if existing.Hash != segment.Hash || !bytes.Equal(existing.Payload, segment.Payload) {
			return fmt.Errorf("%w: seq=%d", ErrSegmentConflict, segment.Seq)
		}
	}
	s.segments[segment.Seq] = segment.Clone()
	s.writes++
	return nil
}

// Len returns the number of distinct sequences in the replica.
func (s *MemorySink) Len() int {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return len(s.segments)
}

// WriteCount returns the number of WriteSegment calls, including retries.
func (s *MemorySink) WriteCount() int64 {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.writes
}

// Segment returns a copy of one replica segment.
func (s *MemorySink) Segment(seq uint64) (Segment, bool) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	segment, ok := s.segments[seq]
	if !ok {
		return Segment{}, false
	}
	return segment.Clone(), true
}

// Snapshot returns all replica segments sorted by sequence.
func (s *MemorySink) Snapshot() []Segment {
	s.mu.RLock()
	defer s.mu.RUnlock()
	result := make([]Segment, 0, len(s.segments))
	for _, segment := range s.segments {
		result = append(result, segment.Clone())
	}
	sort.Slice(result, func(i, j int) bool { return result[i].Seq < result[j].Seq })
	return result
}

// VerifyContiguous checks that sequences 1..max are present, internally
// hash-valid and linked by the expected previous hash.
func (s *MemorySink) VerifyContiguous(max uint64) error {
	s.mu.RLock()
	defer s.mu.RUnlock()

	var previous Hash
	for seq := uint64(1); seq <= max; seq++ {
		segment, ok := s.segments[seq]
		if !ok {
			return &HoleError{Seq: seq}
		}
		if err := segment.Verify(); err != nil {
			return err
		}
		if segment.PrevHash != previous {
			return &AnchorError{Seq: seq, ExpectedPrevHash: previous, ActualPrevHash: segment.PrevHash}
		}
		previous = segment.Hash
	}
	return nil
}
