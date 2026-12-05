package sticktable

import (
	"time"
)

// FreqCtr is a two-period weighted sliding frequency counter, ported from the
// HAProxy freq_ctr data model.
//
// It keeps the count accumulated during the previous full period and the count
// accumulated during the current, still elapsing period. The instantaneous
// rate is linearly interpolated between the two so that a burst at the start
// of a period decays smoothly instead of dropping discontinuously at a period
// boundary.
type FreqCtr struct {
	Period   time.Duration
	CurrTick int64 // millisecond timestamp that began the current period
	Curr     int64 // events counted during the current period
	Past     int64 // events counted during the previous full period
}

// newFreqCtr builds a counter whose first period starts at the given instant.
func newFreqCtr(period time.Duration, nowMs int64) FreqCtr {
	return FreqCtr{Period: period, CurrTick: nowMs}
}

// periodMs reports the period length in whole milliseconds (minimum 1).
func (f FreqCtr) periodMs() int64 {
	ms := f.Period.Milliseconds()
	if ms < 1 {
		ms = 1
	}
	return ms
}

// rollover advances zero or more period boundaries so that CurrTick denotes
// the period containing nowMs, preserving at most one previous period.
func (f *FreqCtr) rollover(nowMs int64) {
	period := f.periodMs()
	age := nowMs - f.CurrTick
	if age < period {
		return
	}
	// At least one boundary was crossed. Exactly one period back is kept as
	// Past; anything older is discarded, matching the sliding two-window model.
	if age < 2*period {
		f.Past = f.Curr
	} else {
		f.Past = 0
	}
	f.Curr = 0
	f.CurrTick = nowMs - age%period
}

// observe accounts for one event at instant now.
func (f *FreqCtr) observe(now time.Time) {
	nowMs := now.UnixMilli()
	f.rollover(nowMs)
	f.Curr++
}

// rateAt returns the interpolated smoothed event rate (events per second) at
// instant now.
//
// rate = (Past * (1 - pos) + Curr) * 1000 / periodMs
// where pos is the fraction of the current period already elapsed.
func (f FreqCtr) rateAt(now time.Time) float64 {
	nowMs := now.UnixMilli()
	period := f.periodMs()
	age := nowMs - f.CurrTick

	// Work on a copy so a read never mutates stored state.
	work := f
	if age >= period {
		work.rollover(nowMs)
		age = nowMs - work.CurrTick
	}
	if age < 0 {
		// Clock moved backwards relative to this counter.
		age = 0
	}

	pos := float64(age) / float64(period)
	interpolated := float64(work.Past)*(1-pos) + float64(work.Curr)
	return interpolated * 1000 / float64(period)
}

// mergeFreqCtr combines two counters for the same period that describe
// disjoint source shards. The counter with the later period start is taken as
// the current timeline and the other is rolled forward to it first; counts
// are then summed per window.
func mergeFreqCtr(a, b FreqCtr) FreqCtr {
	if a.Period == 0 {
		return b
	}
	if b.Period == 0 {
		return a
	}
	// Period lengths are cluster-wide configuration; keep the first seen and
	// align both counters on the later tick.
	period := a.Period
	if b.CurrTick > a.CurrTick {
		a.rollover(b.CurrTick)
		out := a
		out.Period = period
		out.CurrTick = b.CurrTick
		out.Curr += b.Curr
		out.Past += b.Past
		return out
	}
	b.rollover(a.CurrTick)
	b.Period = period
	a.Curr += b.Curr
	a.Past += b.Past
	return a
}
