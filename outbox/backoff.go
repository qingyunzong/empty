package outbox

import (
	"math"
	"time"
)

// BackoffPolicy calculates the delay before attempt. Attempt is zero-based:
// attempt 0 is the delay after the first failed delivery.
type BackoffPolicy interface {
	Delay(attempt int) time.Duration
}

// ExponentialBackoff is the deterministic default retry policy.
type ExponentialBackoff struct {
	Base   time.Duration
	Factor float64
	Max    time.Duration
}

// Delay returns Base * Factor^attempt, capped at Max.
func (b ExponentialBackoff) Delay(attempt int) time.Duration {
	if attempt < 0 {
		attempt = 0
	}
	if b.Base <= 0 {
		return 0
	}
	factor := b.Factor
	if factor <= 1 {
		factor = 1
	}
	delay := float64(b.Base) * math.Pow(factor, float64(attempt))
	if math.IsInf(delay, 1) || math.IsNaN(delay) {
		delay = float64(b.Max)
	}
	if b.Max > 0 && delay > float64(b.Max) {
		delay = float64(b.Max)
	}
	if delay < 0 {
		return b.Base
	}
	return time.Duration(delay)
}

// BackoffFunc adapts a function to a BackoffPolicy.
type BackoffFunc func(attempt int) time.Duration

// Delay implements BackoffPolicy.
func (f BackoffFunc) Delay(attempt int) time.Duration {
	if f == nil {
		return 0
	}
	return f(attempt)
}
