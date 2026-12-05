// Package sticktable implements a bounded, TTL-aware LRU stick-table storage
// engine with HAProxy-style metric columns and per-source CRDT sharding.
package sticktable

import (
	"sync"
	"time"
)

// Clock abstracts wall-clock reads so deterministic tests can advance time.
type Clock interface {
	Now() time.Time
}

// SystemClock reads the operating-system wall clock.
type SystemClock struct{}

// Now implements Clock.
func (SystemClock) Now() time.Time { return time.Now() }

// MockClock is a manually advanced, concurrency-safe clock.
type MockClock struct {
	mu  sync.Mutex
	now time.Time
}

// NewMockClock returns a mock clock pinned at start.
func NewMockClock(start time.Time) *MockClock {
	return &MockClock{now: start}
}

// Now implements Clock.
func (c *MockClock) Now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.now
}

// Advance moves the clock forward by d.
func (c *MockClock) Advance(d time.Duration) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.now = c.now.Add(d)
}
