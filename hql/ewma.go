package hql

import (
	"sync"
	"time"
)

// EWMA is an exponentially weighted moving average. It is safe for
// concurrent use.
type EWMA struct {
	mu    sync.Mutex
	alpha float64
	value float64
	seen  bool
}

// NewEWMA creates an estimator with smoothing factor alpha in (0,1].
// Higher alpha weights recent samples more heavily.
func NewEWMA(alpha float64) *EWMA {
	if alpha <= 0 || alpha > 1 {
		alpha = 0.2
	}
	return &EWMA{alpha: alpha}
}

// Observe incorporates one sample.
func (e *EWMA) Observe(sample float64) {
	e.mu.Lock()
	defer e.mu.Unlock()
	if !e.seen {
		e.value = sample
		e.seen = true
		return
	}
	e.value = e.alpha*sample + (1-e.alpha)*e.value
}

// Value returns the current estimate, or zero before any sample.
func (e *EWMA) Value() float64 {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.value
}

// Seen reports whether at least one sample has been observed.
func (e *EWMA) Seen() bool {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.seen
}

// RateEstimator tracks token consumption per second over observation
// windows. Feed it the number of tokens consumed since the previous
// observation and the elapsed time.
type RateEstimator struct {
	ewma *EWMA
}

// NewRateEstimator builds a consumption-rate estimator.
func NewRateEstimator(alpha float64) *RateEstimator {
	return &RateEstimator{ewma: NewEWMA(alpha)}
}

// Observe records tokens consumed over d. Zero or negative durations are
// ignored to avoid divide-by-zero spikes.
func (r *RateEstimator) Observe(tokens float64, d time.Duration) {
	if d <= 0 || tokens < 0 {
		return
	}
	r.ewma.Observe(tokens / d.Seconds())
}

// RatePerSecond is the EWMA of the consumption rate.
func (r *RateEstimator) RatePerSecond() float64 { return r.ewma.Value() }
