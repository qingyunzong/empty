package hql

import "testing"

func TestEWMAConverges(t *testing.T) {
	e := NewEWMA(0.5)
	e.Observe(100)
	if e.Value() != 100 {
		t.Fatalf("first sample: %v", e.Value())
	}
	e.Observe(200)
	if e.Value() != 150 {
		t.Fatalf("second sample: %v", e.Value())
	}
	for i := 0; i < 50; i++ {
		e.Observe(200)
	}
	if e.Value() < 199 {
		t.Fatalf("did not converge to 200: %v", e.Value())
	}
}

func TestRateEstimator(t *testing.T) {
	r := NewRateEstimator(0.5)
	r.Observe(100, 0)             // ignored: zero duration
	r.Observe(100, 1_000_000_000) // 100 tokens / 1s = 100/s
	if r.RatePerSecond() != 100 {
		t.Fatalf("rate %v want 100", r.RatePerSecond())
	}
}
