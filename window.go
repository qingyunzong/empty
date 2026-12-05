package hotkey

import (
	"math"
	"time"
)

// WindowConfig configures a SlidingWindow. The total window is split into W
// fixed-length ring sub-buckets of length WindowDuration/W; each sub-bucket
// owns an independent CountMinSketch and SpaceSaving tracker.
type WindowConfig struct {
	// WindowDuration is the total active time span of the sliding window.
	WindowDuration time.Duration
	// SubBuckets is W, the number of ring sub-buckets.
	SubBuckets int
	// TopKCapacity is the Space-Saving capacity of every sub-bucket and the
	// candidate union size for global Top-K aggregation.
	TopKCapacity int
	// CMSDepth and CMSWidth configure every sub-bucket Count-Min sketch.
	CMSDepth int
	CMSWidth int
	// Conservative enables Conservative Update for sub-bucket CMS sketches.
	Conservative bool
}

// SlidingWindow is a time-sliding Top-K aggregator built from a ring of W
// fixed-length sub-buckets. Time is aligned to the sub-bucket grid: event
// time t belongs to interval q = floor(t / step), and ring slot q mod W
// owns that interval. When a slot is reused for a new interval its previous
// sub-bucket (exactly the oldest active one after W steps) is reset, so
// expired history is evicted precisely rather than approximated.
//
// Queries aggregate only the active intervals [q-W+1, q]. Frequency queries
// merge the active CMS counters row-wise (exact additive aggregation); global
// Top-K fuses the merged CMS upper estimate with the summed Space-Saving
// certified lower bounds, preserving the Count-Error > threshold guarantee.
type SlidingWindow struct {
	cfg    WindowConfig
	step   time.Duration
	stepNS int64
	ring   []*subBucket
	buffer *CountMinSketch
	now    time.Time
	hasNow bool
}

type subBucket struct {
	period int64 // grid interval index; -1 means empty
	cms    *CountMinSketch
	ss     *SpaceSaving
}

// NewSlidingWindow builds the ring and all sub-bucket structures.
func NewSlidingWindow(cfg WindowConfig) *SlidingWindow {
	cfg = cfg.withDefaults()
	step := cfg.WindowDuration / time.Duration(cfg.SubBuckets)
	if step <= 0 {
		panic("hotkey: WindowDuration must be at least SubBuckets nanoseconds")
	}
	mode := ModeStandard
	if cfg.Conservative {
		mode = ModeConservative
	}
	w := &SlidingWindow{
		cfg:    cfg,
		step:   step,
		stepNS: step.Nanoseconds(),
		ring:   make([]*subBucket, cfg.SubBuckets),
		buffer: NewCountMinWithMode(cfg.CMSDepth, cfg.CMSWidth, ModeStandard),
	}
	for i := range w.ring {
		w.ring[i] = &subBucket{
			period: -1,
			cms:    NewCountMinWithMode(cfg.CMSDepth, cfg.CMSWidth, mode),
			ss:     NewSpaceSaving(cfg.TopKCapacity),
		}
	}
	return w
}

func (c WindowConfig) withDefaults() WindowConfig {
	if c.WindowDuration <= 0 {
		c.WindowDuration = 10 * time.Second
	}
	if c.SubBuckets <= 0 {
		c.SubBuckets = 8
	}
	if c.TopKCapacity <= 0 {
		c.TopKCapacity = 64
	}
	if c.CMSDepth <= 0 {
		c.CMSDepth = 4
	}
	if c.CMSWidth <= 0 {
		c.CMSWidth = 1 << 14
	}
	return c
}

// Step returns the length of one sub-bucket.
func (w *SlidingWindow) Step() time.Duration { return w.step }

// SubBuckets returns W.
func (w *SlidingWindow) SubBuckets() int { return w.cfg.SubBuckets }

// MemoryBytes returns the fixed total footprint of all ring structures.
func (w *SlidingWindow) MemoryBytes() int {
	total := 0
	for _, sb := range w.ring {
		total += sb.cms.MemoryBytes() + sb.ss.MemoryBytes()
	}
	return total + w.buffer.MemoryBytes() + 64
}

// Observe records one occurrence of key at the current wall clock.
func (w *SlidingWindow) Observe(key string) {
	w.ObserveAt(key, 1, time.Now())
}

// ObserveAt records weight occurrences of key at timestamp at, rotating and
// evicting the owning ring slot when the grid interval changes.
func (w *SlidingWindow) ObserveAt(key string, weight uint64, at time.Time) {
	if weight == 0 {
		return
	}
	w.now = at
	w.hasNow = true
	q := w.interval(at)
	slot := w.ring[int(q%int64(w.cfg.SubBuckets))]
	if slot.period != q {
		slot.period = q
		slot.cms.Reset()
		slot.ss.Reset()
	}
	slot.cms.UpdateN(key, weight)
	slot.ss.UpdateN(key, weight)
}

// Advance moves the window clock to at, proactively rotating the current
// ring slot and purging any sub-bucket whose interval has fallen outside the
// active range (for example after a time jump).
func (w *SlidingWindow) Advance(at time.Time) {
	w.now = at
	w.hasNow = true
	q := w.interval(at)
	oldestActive := q - int64(w.cfg.SubBuckets) + 1
	for _, slot := range w.ring {
		if slot.period < 0 {
			continue
		}
		if slot.period < oldestActive {
			slot.period = -1
			slot.cms.Reset()
			slot.ss.Reset()
		}
	}
	idx := int(q % int64(w.cfg.SubBuckets))
	slot := w.ring[idx]
	if slot.period != q {
		slot.period = q
		slot.cms.Reset()
		slot.ss.Reset()
	}
}

// Frequency returns the exact-aggregation Count-Min estimate of key over the
// active window at the latest observed/advanced timestamp.
func (w *SlidingWindow) Frequency(key string) uint64 {
	if !w.hasNow {
		return 0
	}
	return w.FrequencyAt(key, w.now)
}

// FrequencyAt returns the merged CMS estimate of key over the active window
// containing at. Merging happens counter-row-wise, so this is the estimate of
// the union of active sub-buckets rather than a sum of per-bucket minima.
func (w *SlidingWindow) FrequencyAt(key string, at time.Time) uint64 {
	return w.mergedCMS(at).Estimate(key)
}

// MergedCMS returns an independent clone of the CMS obtained by merging all
// active sub-bucket sketches at the latest timestamp.
func (w *SlidingWindow) MergedCMS() *CountMinSketch {
	if !w.hasNow {
		return NewCountMinWithMode(w.cfg.CMSDepth, w.cfg.CMSWidth, w.cfg.ConservativeMode())
	}
	return w.mergedCMS(w.now).Clone()
}

func (c WindowConfig) ConservativeMode() Mode {
	if c.Conservative {
		return ModeConservative
	}
	return ModeStandard
}

// ActiveSubBuckets returns the number of non-expired sub-buckets currently
// participating in aggregation.
func (w *SlidingWindow) ActiveSubBuckets() int {
	if !w.hasNow {
		return 0
	}
	return len(w.activeBuckets(w.interval(w.now)))
}

// TopK returns up to k global hotspot items over the active window at the
// latest timestamp, ranked by the merged CMS Count. Each item carries the
// fused certified Lower bound from the summed Space-Saving summaries.
func (w *SlidingWindow) TopK(k int) []HotItem {
	if !w.hasNow {
		return nil
	}
	return w.buildTopK(k, w.now, false)
}

// TopKAt is TopK evaluated at timestamp at without mutating the window clock.
func (w *SlidingWindow) TopKAt(k int, at time.Time) []HotItem {
	return w.buildTopK(k, at, false)
}

// TopKInterpolated evaluates TopKAt while rate-projecting the newest (partial)
// sub-bucket: its contributions are scaled by step/elapsed so a query made
// partway through an interval extrapolates the in-progress bucket to a full
// sub-bucket. The scaling is a reporting projection, not a certified bound.
func (w *SlidingWindow) TopKInterpolated(k int, at time.Time) []HotItem {
	return w.buildTopK(k, at, true)
}

// GuaranteedHeavyHitters returns window keys whose fused certified lower bound
// is strictly above threshold.
func (w *SlidingWindow) GuaranteedHeavyHitters(threshold uint64) []HotItem {
	var out []HotItem
	for _, item := range w.TopK(0) {
		if item.Lower > threshold {
			out = append(out, item)
		}
	}
	return out
}

func (w *SlidingWindow) interval(at time.Time) int64 {
	return at.UnixNano() / w.stepNS
}

func (w *SlidingWindow) activeBuckets(q int64) []*subBucket {
	oldestActive := q - int64(w.cfg.SubBuckets) + 1
	var active []*subBucket
	for _, slot := range w.ring {
		if slot.period >= oldestActive && slot.period <= q {
			active = append(active, slot)
		}
	}
	return active
}

// mergedCMS merges active sub sketches row-wise into the reusable buffer and
// returns it. The returned sketch is invalidated by the next merge call.
func (w *SlidingWindow) mergedCMS(at time.Time) *CountMinSketch {
	q := w.interval(at)
	w.buffer.Reset()
	for _, slot := range w.activeBuckets(q) {
		if err := w.buffer.Merge(slot.cms); err != nil {
			panic("hotkey: internal sub-bucket CMS merge failed: " + err.Error())
		}
	}
	return w.buffer
}

func (w *SlidingWindow) buildTopK(k int, at time.Time, interpolate bool) []HotItem {
	q := w.interval(at)
	active := w.activeBuckets(q)
	if len(active) == 0 {
		return nil
	}

	keySet := make(map[string]struct{})
	for _, slot := range active {
		for _, item := range slot.ss.Snapshot() {
			keySet[item.Key] = struct{}{}
		}
	}
	if len(keySet) == 0 {
		return nil
	}

	items := make([]HotItem, 0, len(keySet))
	if !interpolate {
		merged := w.mergedCMS(at)
		lower := make(map[string]uint64, len(keySet))
		for _, slot := range active {
			for _, item := range slot.ss.Snapshot() {
				lower[item.Key] += item.Lower
			}
		}
		for key := range keySet {
			count := merged.Estimate(key)
			low := lower[key]
			errorBound := uint64(0)
			if count >= low {
				errorBound = count - low
			} else {
				// Defensive: the fused CMS upper bound must dominate the
				// summed SS lower bound by construction.
				low = count
			}
			items = append(items, HotItem{Key: key, Count: count, Error: errorBound, Lower: low})
		}
	} else {
		cmsScaled := make(map[string]float64, len(keySet))
		lowerScaled := make(map[string]float64, len(keySet))
		for _, slot := range active {
			scale := w.projectionScale(slot, q, at)
			for key := range keySet {
				cmsScaled[key] += float64(slot.cms.Estimate(key)) * scale
				if item, ok := slot.ss.Lookup(key); ok {
					lowerScaled[key] += float64(item.Lower) * scale
				}
			}
		}
		for key := range keySet {
			count := uint64(math.Round(cmsScaled[key]))
			low := uint64(math.Round(lowerScaled[key]))
			if low > count {
				low = count
			}
			items = append(items, HotItem{Key: key, Count: count, Error: count - low, Lower: low})
		}
	}

	sortHotItems(items)
	if k > 0 && k < len(items) {
		items = items[:k]
	}
	return items
}

// projectionScale returns the rate extrapolation factor for the interval-q
// bucket when querying at at. Full buckets and completed intervals scale by 1.
func (w *SlidingWindow) projectionScale(slot *subBucket, q int64, at time.Time) float64 {
	if slot.period != q {
		return 1
	}
	elapsed := at.UnixNano() - q*w.stepNS
	if elapsed > 0 && elapsed < w.stepNS {
		return float64(w.stepNS) / float64(elapsed)
	}
	return 1
}
