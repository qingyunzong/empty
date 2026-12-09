// Package barrier provides a monotonic logical clock and a causal fence.
//
// The logical sequence is the only ordering used to decide whether a cleanup
// decision is visible. Wall-clock readings are carried as observations for
// TTL evaluation and are never used to reorder cleanup batches.
package barrier

import (
	"context"
	"sync"
	"time"
)

// Stamp is a monotonic logical event stamp paired with a wall-clock observation.
type Stamp struct {
	Logical uint64
	At      time.Time
}

// Before reports whether s is causally earlier than other by logical order.
func (s Stamp) Before(other Stamp) bool { return s.Logical < other.Logical }

// After reports whether s is causally later than other by logical order.
func (s Stamp) After(other Stamp) bool { return s.Logical > other.Logical }

// Clock issues strictly increasing logical stamps.
type Clock struct {
	mu      sync.Mutex
	logical uint64
}

// NewClock creates a clock starting at zero.
func NewClock() *Clock { return &Clock{} }

// Now issues the next monotonic stamp.
func (c *Clock) Now() Stamp {
	c.mu.Lock()
	c.logical++
	logical := c.logical
	c.mu.Unlock()
	return Stamp{Logical: logical, At: time.Now()}
}

// Next returns the next logical sequence value.
func (c *Clock) Next() uint64 { return c.Now().Logical }

// Current returns the last issued logical value.
func (c *Clock) Current() uint64 {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.logical
}

// Restore moves the clock forward to a durable high-water mark. It never moves
// the counter backwards.
func (c *Clock) Restore(logical uint64) {
	c.mu.Lock()
	if logical > c.logical {
		c.logical = logical
	}
	c.mu.Unlock()
}

type waitRequest struct {
	seq   uint64
	ready chan struct{}
}

// Barrier is a monotonic fence. Advance publishes a durable causal sequence and
// wakes every waiter whose requested sequence has been reached.
type Barrier struct {
	clock   *Clock
	mu      sync.Mutex
	reached uint64
	waiters []*waitRequest
}

// New creates a barrier with its own monotonic clock.
func New() *Barrier { return &Barrier{clock: NewClock()} }

// Clock returns the barrier's logical clock.
func (b *Barrier) Clock() *Clock { return b.clock }

// Issue issues a monotonic logical stamp.
func (b *Barrier) Issue() Stamp { return b.clock.Now() }

// Restore restores both the event clock and the reached fence.
func (b *Barrier) Restore(logical uint64) {
	b.clock.Restore(logical)
	b.Advance(logical)
}

// Reached returns the highest published cleanup sequence.
func (b *Barrier) Reached() uint64 {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.reached
}

// Ready reports whether seq has been published.
func (b *Barrier) Ready(seq uint64) bool { return b.Reached() >= seq }

// Advance advances the fence to seq and wakes compatible waiters.
func (b *Barrier) Advance(seq uint64) {
	b.mu.Lock()
	if seq > b.reached {
		b.reached = seq
	}
	pending := make([]*waitRequest, 0, len(b.waiters))
	for _, waiter := range b.waiters {
		if waiter.seq <= b.reached {
			close(waiter.ready)
		} else {
			pending = append(pending, waiter)
		}
	}
	b.waiters = pending
	b.mu.Unlock()
}

// Wait blocks until seq is reached or ctx is canceled.
func (b *Barrier) Wait(ctx context.Context, seq uint64) error {
	if ctx == nil {
		ctx = context.Background()
	}

	b.mu.Lock()
	if b.reached >= seq {
		b.mu.Unlock()
		return nil
	}
	waiter := &waitRequest{seq: seq, ready: make(chan struct{}, 1)}
	b.waiters = append(b.waiters, waiter)
	b.mu.Unlock()

	select {
	case <-waiter.ready:
		return nil
	case <-ctx.Done():
		b.remove(waiter)
		return ctx.Err()
	}
}

func (b *Barrier) remove(target *waitRequest) {
	b.mu.Lock()
	defer b.mu.Unlock()
	for i, waiter := range b.waiters {
		if waiter == target {
			b.waiters = append(b.waiters[:i], b.waiters[i+1:]...)
			return
		}
	}
}
