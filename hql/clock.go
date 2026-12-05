package hql

import (
	"sync"
	"time"
)

// Clock abstracts the time source so that lease expiry, token refill and
// adaptive prefetch logic can be exercised deterministically in tests.
//
// Implementations should prefer monotonic readings: time.Time returned by
// time.Now carries a monotonic reading and Sub uses it, which makes the
// whole system immune to wall-clock adjustments on a single node.
type Clock interface {
	Now() time.Time
	Sleep(d time.Duration)
}

// SystemClock is the production Clock backed by the Go runtime.
type SystemClock struct{}

func (SystemClock) Now() time.Time        { return time.Now() }
func (SystemClock) Sleep(d time.Duration) { time.Sleep(d) }

// FakeClock is a manually advanced Clock. Advance moves both the visible
// wall time and the monotonic-like reading used by Sub.
type FakeClock struct {
	mu sync.Mutex
	t  time.Time
}

// NewFakeClock returns a FakeClock seeded at the Unix epoch.
func NewFakeClock() *FakeClock {
	return &FakeClock{t: time.Unix(0, 0)}
}

func (c *FakeClock) Now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.t
}

// Sleep panics: blocking sleeps are meaningless for a manually driven
// clock; tests should call Advance instead.
func (c *FakeClock) Sleep(d time.Duration) {
	panic("hql: FakeClock does not support Sleep; use Advance")
}

// Advance moves the clock forward by d and returns the new reading.
func (c *FakeClock) Advance(d time.Duration) time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.t = c.t.Add(d)
	return c.t
}
