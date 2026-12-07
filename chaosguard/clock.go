package chaosguard

import "sync"

// VirtualClock is a deterministic, manually advanced time source. Drill
// scheduling logic uses it instead of wall-clock time so tests and replay
// pipelines observe identical tick ordering.
type VirtualClock struct {
	mu  sync.Mutex
	now int64
}

// NewVirtualClock starts the clock at an arbitrary virtual epoch tick.
func NewVirtualClock(startTick int64) *VirtualClock {
	return &VirtualClock{now: startTick}
}

// Now returns the current virtual tick.
func (c *VirtualClock) Now() int64 {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.now
}

// Advance moves the clock forward. Negative or zero deltas are ignored so the
// clock is monotonic.
func (c *VirtualClock) Advance(ticks int64) int64 {
	c.mu.Lock()
	defer c.mu.Unlock()
	if ticks > 0 {
		c.now += ticks
	}
	return c.now
}
