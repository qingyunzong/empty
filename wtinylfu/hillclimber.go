package wtinylfu

// hillClimber periodically nudges the Window/Main split toward the better
// performing configuration, mirroring Caffeine's adaptive tuning.
//
// Each adaptation compares the current window hit rate with the previous one.
// The window percentage keeps moving in the same direction while the hit rate
// improves, otherwise the direction is reversed; step sizes are small so a
// single noisy period cannot cause a violent rebalance.
type hillClimber struct {
	step           float64
	minWindowPct   float64
	maxWindowPct   float64
	windowPct      float64
	direction      int
	prevWindowRate float64
	hasPrevious    bool
	windowHits     int64
	windowAccess   int64
	mainHits       int64
	mainAccess     int64
}

func newHillClimber(initialPct, step, minPct, maxPct float64) *hillClimber {
	return &hillClimber{
		step:         step,
		minWindowPct: minPct,
		maxWindowPct: maxPct,
		windowPct:    initialPct,
		direction:    1,
	}
}

// record logs one access; hit additionally bumps the hit counters of the
// segment the accessed node lived in.
func (h *hillClimber) record(seg segment, hit bool) {
	switch seg {
	case segWindow:
		h.windowAccess++
		if hit {
			h.windowHits++
		}
	case segProbation, segProtected:
		h.mainAccess++
		if hit {
			h.mainHits++
		}
	}
}

// adapt runs one tuning round and returns the new window percentage.
func (h *hillClimber) adapt() float64 {
	var rate float64
	if h.windowAccess > 0 {
		rate = float64(h.windowHits) / float64(h.windowAccess)
	}

	if h.hasPrevious {
		if rate >= h.prevWindowRate {
			// Keep or strengthen the current direction.
			h.windowPct += h.step * float64(h.direction)
		} else {
			h.direction = -h.direction
			h.windowPct += h.step * float64(h.direction)
		}
	}

	if h.windowPct > h.maxWindowPct {
		h.windowPct = h.maxWindowPct
		h.direction = -1
	} else if h.windowPct < h.minWindowPct {
		h.windowPct = h.minWindowPct
		h.direction = 1
	}

	h.prevWindowRate = rate
	h.hasPrevious = true
	h.windowHits = 0
	h.windowAccess = 0
	h.mainHits = 0
	h.mainAccess = 0
	return h.windowPct
}

// protectedRatio is the fixed share of Main capacity assigned to Protected.
func protectedRatio() float64 { return 0.8 }
