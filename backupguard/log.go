package backupguard

import (
	"context"
	"fmt"
	"sort"
	"sync"
)

// SegmentSource is the read side of the active local log engine.
type SegmentSource interface {
	GetSegment(seq uint64) (Segment, error)
	WaitForNext(ctx context.Context, next uint64) error
	HighWater() uint64
}

// SegmentDeleter removes persisted segments up to an inclusive sequence.
type SegmentDeleter interface {
	DeleteUpTo(through uint64) []uint64
}

// SegmentLog is a concurrency-safe in-memory implementation of an append-only
// segment log. It models the immutable, already-persisted segments exposed by
// the active local engine. The coordination package depends only on the small
// SegmentSource/SegmentDeleter interfaces, so a file-backed engine can be
// substituted.
type SegmentLog struct {
	mu       sync.RWMutex
	segments map[uint64]Segment
	nextSeq  uint64
	lastHash Hash
	waiters  map[chan struct{}]struct{}
}

// NewSegmentLog creates an empty segment log.
func NewSegmentLog() *SegmentLog {
	return &SegmentLog{
		segments: make(map[uint64]Segment),
		waiters:  make(map[chan struct{}]struct{}),
	}
}

// Publish appends and commits one immutable segment. Sequence allocation and
// hash-chain linkage are serialized; payloads are copied before storage.
func (l *SegmentLog) Publish(payload []byte) (Segment, error) {
	payloadCopy := append(make([]byte, 0, len(payload)), payload...)

	l.mu.Lock()
	seq := l.nextSeq + 1
	previous := l.lastHash
	segment := Segment{
		Seq:      seq,
		PrevHash: previous,
		Payload:  payloadCopy,
		Hash:     SegmentHash(seq, previous, payloadCopy),
	}
	l.segments[seq] = segment
	l.nextSeq = seq
	l.lastHash = segment.Hash
	l.broadcastLocked()
	l.mu.Unlock()

	return segment.Clone(), nil
}

// GetSegment returns an independent copy of the segment at seq.
func (l *SegmentLog) GetSegment(seq uint64) (Segment, error) {
	l.mu.RLock()
	segment, ok := l.segments[seq]
	l.mu.RUnlock()
	if !ok {
		return Segment{}, fmt.Errorf("%w: seq=%d", ErrSegmentNotFound, seq)
	}
	return segment.Clone(), nil
}

// HighWater returns the highest published sequence, including segments that
// have since been truncated.
func (l *SegmentLog) HighWater() uint64 {
	l.mu.RLock()
	defer l.mu.RUnlock()
	return l.nextSeq
}

// Len returns the number of segments currently retained.
func (l *SegmentLog) Len() int {
	l.mu.RLock()
	defer l.mu.RUnlock()
	return len(l.segments)
}

// DeleteUpTo removes all retained segments with seq <= through and returns the
// deleted sequences in ascending order.
func (l *SegmentLog) DeleteUpTo(through uint64) []uint64 {
	l.mu.Lock()
	defer l.mu.Unlock()
	deleted := make([]uint64, 0)
	for seq := range l.segments {
		if seq <= through {
			delete(l.segments, seq)
			deleted = append(deleted, seq)
		}
	}
	sort.Slice(deleted, func(i, j int) bool { return deleted[i] < deleted[j] })
	return deleted
}

// WaitForNext blocks until at least next has been published or ctx ends.
func (l *SegmentLog) WaitForNext(ctx context.Context, next uint64) error {
	if ctx == nil {
		ctx = context.Background()
	}
	notify := make(chan struct{}, 1)

	l.mu.Lock()
	if l.nextSeq >= next {
		l.mu.Unlock()
		return nil
	}
	l.waiters[notify] = struct{}{}
	l.mu.Unlock()

	defer func() {
		l.mu.Lock()
		delete(l.waiters, notify)
		l.mu.Unlock()
	}()

	for {
		select {
		case <-notify:
			l.mu.RLock()
			ready := l.nextSeq >= next
			l.mu.RUnlock()
			if ready {
				return nil
			}
		case <-ctx.Done():
			return ctx.Err()
		}
	}
}

func (l *SegmentLog) broadcastLocked() {
	for notify := range l.waiters {
		select {
		case notify <- struct{}{}:
		default:
		}
	}
}
