package sticktable

import (
	"math"
	"testing"
	"time"
)

const eps = 1e-9

func almost(t *testing.T, got, want float64) {
	t.Helper()
	if math.Abs(got-want) > eps {
		t.Fatalf("rate = %.12f, want %.12f", got, want)
	}
}

func TestFreqCtrInterpolation(t *testing.T) {
	start := time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)
	period := 10 * time.Second
	f := newFreqCtr(period, start.UnixMilli())

	// 100 events in the first period; smoothed rate starts at 100/s and
	// decays linearly to 0 as the window slides.
	for i := 0; i < 100; i++ {
		f.observe(start)
	}
	// Rate is events per second: 100 events over a 10s window starts at
	// 10/s and decays linearly to zero across the period.
	almost(t, f.rateAt(start), 10.0)
	// Halfway through the period no rollover has happened: all 100 events
	// are still in the current window, so the rate reads 10/s until the
	// boundary is crossed (HAProxy keeps Past empty before the first roll).
	almost(t, f.rateAt(start.Add(5*time.Second)), 10.0)
	almost(t, f.rateAt(start.Add(9990*time.Millisecond)), 10.0)

	// Crossing the boundary moves the 100 events into Past; no new events
	// means interpolation starts at 100/s again and decays to zero.
	at := start.Add(10 * time.Second)
	almost(t, f.rateAt(at), 10.0)
	almost(t, f.rateAt(at.Add(5*time.Second)), 5.0)
	almost(t, f.rateAt(at.Add(9990*time.Millisecond)), 0.01)

	// 30 fresh events during the second period: rate = 100*(1-pos)+30.
	for i := 0; i < 30; i++ {
		f.observe(at.Add(time.Second))
	}
	almost(t, f.rateAt(at.Add(time.Second)), 10*0.9+3)
	almost(t, f.rateAt(at.Add(5*time.Second)), 10*0.5+3)

	// Two periods later the old window is gone entirely.
	almost(t, f.rateAt(start.Add(30*time.Second)), 0.0)
}

func TestFreqCtrMergeDisjointShards(t *testing.T) {
	start := time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)
	period := 10 * time.Second

	a := newFreqCtr(period, start.UnixMilli())
	b := newFreqCtr(period, start.UnixMilli())
	for i := 0; i < 60; i++ {
		a.observe(start.Add(2 * time.Second))
	}
	for i := 0; i < 40; i++ {
		b.observe(start.Add(2 * time.Second))
	}

	merged := mergeFreqCtr(a, b)
	// Disjoint sources sum; at pos=0.2: (Past=0)*(1-pos) + 100 => 100/s.
	almost(t, merged.rateAt(start.Add(2*time.Second)), 10.0)

	// Rollover keeps both shards' history additive.
	at := start.Add(10 * time.Second)
	almost(t, merged.rateAt(at), 10.0)
}

func TestFreqCtrMergeAlignedTick(t *testing.T) {
	start := time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)
	period := time.Second

	older := newFreqCtr(period, start.UnixMilli())
	older.observe(start)
	newer := newFreqCtr(period, start.Add(period).UnixMilli())
	newer.observe(start.Add(period))

	merged := mergeFreqCtr(older, newer)
	// At the second-period start: Past carries the older shard's count and
	// Curr the newer one; smoothed rate is 2/s.
	almost(t, merged.rateAt(start.Add(period)), 2.0)
}
