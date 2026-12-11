package adsb

import (
	"sync"
	"time"
)

// CPRWindow keeps the latest even and odd airborne position for one aircraft
// or track. Its state is two small report values and does not grow with the
// capture length.
type CPRWindow struct {
	mu       sync.Mutex
	even     PositionReport
	odd      PositionReport
	haveEven bool
	haveOdd  bool
}

// NewCPRWindow creates an empty single-track CPR pairing window.
func NewCPRWindow() *CPRWindow {
	return &CPRWindow{}
}

// Observe stores a position report and, when the opposite parity is available,
// returns the globally resolved pair. It returns nil pair while waiting for
// the first opposite-parity frame. Timestamps on reports are used for the
// 10-second airborne window and for selecting the newer coordinate; a later
// timestamp on an older parity is handled as reordered input rather than
// treated as a protocol error.
func (w *CPRWindow) Observe(report *PositionReport) (*CPRPair, error) {
	return w.ObserveAt(report, time.Time{})
}

// ObserveAt is Observe with an explicit capture/reception timestamp used when
// report.Time is zero.
func (w *CPRWindow) ObserveAt(report *PositionReport, observedAt time.Time) (*CPRPair, error) {
	if w == nil {
		return nil, ErrNilFrame
	}
	if report == nil {
		return nil, ErrInvalidCPR
	}

	w.mu.Lock()
	defer w.mu.Unlock()

	stored := *report
	if stored.Time.IsZero() && !observedAt.IsZero() {
		stored.Time = observedAt
	}
	if stored.Odd {
		w.odd = stored
		w.haveOdd = true
	} else {
		w.even = stored
		w.haveEven = true
	}

	if !w.haveEven || !w.haveOdd {
		return nil, nil
	}
	return PairPosition(&w.even, &w.odd, DefaultCPRPairWindow, stored.Odd)
}

// Reset clears both cached parity reports.
func (w *CPRWindow) Reset() {
	w.mu.Lock()
	defer w.mu.Unlock()
	w.even = PositionReport{}
	w.odd = PositionReport{}
	w.haveEven = false
	w.haveOdd = false
}

// BufferedReports returns the number of cached parity slots (0, 1 or 2).
func (w *CPRWindow) BufferedReports() int {
	w.mu.Lock()
	defer w.mu.Unlock()
	count := 0
	if w.haveEven {
		count++
	}
	if w.haveOdd {
		count++
	}
	return count
}
