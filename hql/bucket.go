package hql

import (
	"math"
	"sync"
	"time"
)

// Bucket is a virtual token bucket whose state is evaluated lazily against
// a monotonic nanosecond clock. Tokens accrue at Rate tokens/second up to
// Burst. All arithmetic is done in float64 so weighted costs (tokens,
// bytes, request tokens) are first-class citizens.
//
// A Bucket is safe for concurrent use; its mutex is deliberately narrow so
// a tree of buckets scales with the number of independent hot paths.
type Bucket struct {
	mu     sync.Mutex
	rate   float64 // tokens per second
	burst  float64 // hard capacity, never exceeded
	tokens float64 // available tokens at last
	last   time.Time
	clock  Clock

	granted  float64 // cumulative tokens granted (including borrowed away)
	returned float64 // cumulative tokens given back (returns, expiries)
	denied   float64 // cumulative tokens that could not be served hard
}

// BucketConfig configures a Bucket.
type BucketConfig struct {
	Rate  float64
	Burst float64
	Clock Clock
}

// NewBucket creates a bucket starting full at the clock's current time.
func NewBucket(cfg BucketConfig) *Bucket {
	if cfg.Clock == nil {
		cfg.Clock = SystemClock{}
	}
	if cfg.Burst < 0 {
		cfg.Burst = 0
	}
	if cfg.Rate < 0 {
		cfg.Rate = 0
	}
	return &Bucket{
		rate:   cfg.Rate,
		burst:  cfg.Burst,
		tokens: cfg.Burst,
		last:   cfg.Clock.Now(),
		clock:  cfg.Clock,
	}
}

// refill brings the bucket up to date for the current instant.
// Caller must hold b.mu.
func (b *Bucket) refill() {
	now := b.clock.Now()
	elapsed := now.Sub(b.last).Seconds()
	if elapsed > 0 {
		b.tokens = math.Min(b.burst, b.tokens+elapsed*b.rate)
		b.last = now
	}
}

// Available returns the tokens that could be taken immediately.
func (b *Bucket) Available() float64 {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.refill()
	return b.tokens
}

// TakeHard atomically removes cost tokens. It refuses to overdraw: when the
// bucket cannot cover cost it returns (0, wait) without changing state,
// where wait is the time until cost tokens would be available.
func (b *Bucket) TakeHard(cost float64) (got float64, wait time.Duration) {
	if cost <= 0 {
		return 0, 0
	}
	b.mu.Lock()
	defer b.mu.Unlock()
	b.refill()
	if b.tokens >= cost {
		b.tokens -= cost
		b.granted += cost
		return cost, 0
	}
	b.denied += cost - b.tokens
	return 0, b.waitForLocked(cost - b.tokens)
}

// Take removes up to cost tokens, serving whatever is immediately available
// (possibly zero). It never overdraws.
func (b *Bucket) Take(cost float64) float64 {
	if cost <= 0 {
		return 0
	}
	b.mu.Lock()
	defer b.mu.Unlock()
	b.refill()
	got := math.Min(cost, b.tokens)
	b.tokens -= got
	b.granted += got
	if got < cost {
		b.denied += cost - got
	}
	return got
}

// Put returns tokens to the bucket. Returns are clamped at Burst so a
// rollback or lease return can never inflate capacity beyond the hard cap.
func (b *Bucket) Put(n float64) float64 {
	if n <= 0 {
		return 0
	}
	b.mu.Lock()
	defer b.mu.Unlock()
	b.refill()
	room := b.burst - b.tokens
	accepted := math.Min(n, room)
	if accepted < 0 {
		accepted = 0
	}
	b.tokens += accepted
	b.returned += accepted
	return accepted
}

// WaitFor reports how long until cost tokens are available without
// reserving them.
func (b *Bucket) WaitFor(cost float64) time.Duration {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.refill()
	if b.tokens >= cost {
		return 0
	}
	return b.waitForLocked(cost - b.tokens)
}

// Caller must hold b.mu.
func (b *Bucket) waitForLocked(deficit float64) time.Duration {
	if b.rate <= 0 {
		// A zero-rate bucket can only ever serve its current burst.
		return time.Duration(math.MaxInt64)
	}
	secs := deficit / b.rate
	d := time.Duration(secs * float64(time.Second))
	if d < 0 {
		return 0
	}
	return d
}

// Stats is a point-in-time accounting snapshot of a bucket.
type Stats struct {
	Available float64
	Granted   float64
	Returned  float64
	Denied    float64
	Rate      float64
	Burst     float64
}

// Snapshot returns the current accounting snapshot.
func (b *Bucket) Snapshot() Stats {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.refill()
	return Stats{
		Available: b.tokens,
		Granted:   b.granted,
		Returned:  b.returned,
		Denied:    b.denied,
		Rate:      b.rate,
		Burst:     b.burst,
	}
}
