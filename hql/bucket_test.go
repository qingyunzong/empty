package hql

import (
	"math"
	"testing"
	"time"
)

func approx(got, want, tol float64) bool {
	return math.Abs(got-want) <= tol
}

func TestBucketHardTakeAndRefill(t *testing.T) {
	clk := NewFakeClock()
	b := NewBucket(BucketConfig{Rate: 10, Burst: 5, Clock: clk})

	if got, wait := b.TakeHard(5); got != 5 || wait != 0 {
		t.Fatalf("initial full take: got %v wait %v", got, wait)
	}
	if got, wait := b.TakeHard(1); got != 0 || wait <= 0 {
		t.Fatalf("empty bucket should refuse with wait, got %v wait %v", got, wait)
	}
	// State must be untouched after a failed hard take.
	if s := b.Snapshot(); !approx(s.Available, 0, 1e-9) {
		t.Fatalf("failed take mutated state: %+v", s)
	}

	clk.Advance(500 * time.Millisecond) // +5 tokens at 10/s
	if got := b.Available(); !approx(got, 5, 1e-9) {
		t.Fatalf("refill: got %v want 5", got)
	}
	clk.Advance(time.Second) // would produce 10 but burst clamps at 5
	if got := b.Available(); !approx(got, 5, 1e-9) {
		t.Fatalf("burst clamp: got %v want 5", got)
	}
}

func TestBucketSoftTakeAndPutClamp(t *testing.T) {
	clk := NewFakeClock()
	b := NewBucket(BucketConfig{Rate: 0, Burst: 10, Clock: clk})

	if got := b.Take(7); got != 7 {
		t.Fatalf("soft take: got %v want 7", got)
	}
	if got := b.Take(5); got != 3 {
		t.Fatalf("partial soft take: got %v want 3", got)
	}
	accepted := b.Put(100)
	if !approx(accepted, 10, 1e-9) {
		t.Fatalf("put clamp: accepted %v want 10", accepted)
	}
	if got := b.Available(); !approx(got, 10, 1e-9) {
		t.Fatalf("after put: got %v want 10", got)
	}
}

func TestBucketZeroRateWaitForever(t *testing.T) {
	clk := NewFakeClock()
	b := NewBucket(BucketConfig{Rate: 0, Burst: 1, Clock: clk})
	b.TakeHard(1)
	if got, wait := b.TakeHard(1); got != 0 || wait != time.Duration(math.MaxInt64) {
		t.Fatalf("zero-rate wait: got %v wait %v", got, wait)
	}
}
