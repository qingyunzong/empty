package hotkey

import (
	"testing"
	"time"
)

func windowTime(base time.Time, q int, offset time.Duration) time.Time {
	return base.Add(time.Duration(q) * time.Second).Add(offset)
}

// TestSlidingWindow_EvictsOldHotspot is the headline rotation test: an old
// hotspot lives only in sub-bucket q0; after the ring advances W steps the
// q0 slot is reused and the old hotspot must disappear from global Top-K while
// the switched-to hotspot takes rank 1.
func TestSlidingWindow_EvictsOldHotspot(t *testing.T) {
	const W = 4
	base := time.Date(2026, 6, 1, 12, 0, 0, 0, time.UTC)
	w := NewSlidingWindow(WindowConfig{
		WindowDuration: W * time.Second,
		SubBuckets:     W,
		TopKCapacity:   32,
		CMSDepth:       4,
		CMSWidth:       1 << 16,
		Conservative:   true,
	})

	// Phase 1: old hotspot "old-hot" is concentrated entirely in interval q0.
	w.ObserveAt("old-hot", 14000, windowTime(base, 0, 100*time.Millisecond))
	w.ObserveAt("filler-a", 100, windowTime(base, 0, 200*time.Millisecond))

	// Phase 2: traffic migrates to "new-hot" across q1..q4.
	w.ObserveAt("new-hot", 3000, windowTime(base, 1, 100*time.Millisecond))
	w.ObserveAt("new-hot", 8000, windowTime(base, 2, 100*time.Millisecond))
	w.ObserveAt("new-hot", 15000, windowTime(base, 3, 100*time.Millisecond))

	// At q2 the old bucket (q0) is still inside the active window [0,2].
	mid := w.TopKAt(5, windowTime(base, 2, 500*time.Millisecond))
	if len(mid) == 0 || mid[0].Key != "old-hot" {
		t.Fatalf("before rotation rank1 = %+v, want old-hot", mid)
	}
	if mid[0].Count < 14000 {
		t.Fatalf("old-hot count before eviction = %d, want >= 14000", mid[0].Count)
	}

	// q4 reuses ring slot 0 (q mod W == 0), precisely evicting the q0 bucket.
	w.ObserveAt("new-hot", 30000, windowTime(base, 4, 100*time.Millisecond))

	after := w.TopKAt(5, windowTime(base, 4, 500*time.Millisecond))
	if len(after) == 0 || after[0].Key != "new-hot" {
		t.Fatalf("after switch rank1 = %+v, want new-hot", after)
	}
	if containsKey(after, "old-hot") {
		t.Fatalf("old-hot survived eviction: %+v", after)
	}

	oldFreq := w.FrequencyAt("old-hot", windowTime(base, 4, 500*time.Millisecond))
	t.Logf("post-eviction old-hot CMS frequency (collision residual): %d; new-hot count=%d", oldFreq, after[0].Count)
	if oldFreq > 100 {
		t.Fatalf("old-hot collision residual %d too large after eviction", oldFreq)
	}
	if after[0].Count < 56000 {
		t.Fatalf("new-hot aggregated count=%d, want >= 56000", after[0].Count)
	}

	// White-box: slot 0 now owns interval q4 and no longer tracks old-hot.
	slot0 := w.ring[0]
	wantPeriod := w.interval(windowTime(base, 4, 500*time.Millisecond))
	if slot0.period != wantPeriod {
		t.Fatalf("ring[0].period = %d, want %d", slot0.period, wantPeriod)
	}
	if _, ok := slot0.ss.Lookup("old-hot"); ok {
		t.Fatal("evicted slot still contains old-hot in its Stream-Summary")
	}
	if w.ActiveSubBuckets() != W {
		t.Fatalf("active sub-buckets = %d, want %d", w.ActiveSubBuckets(), W)
	}
}

// TestSlidingWindow_PreciseRingRotation checks one-step eviction with W=2 and
// the Advance purge path across a time jump.
func TestSlidingWindow_PreciseRingRotation(t *testing.T) {
	w := NewSlidingWindow(WindowConfig{
		WindowDuration: 2 * time.Second,
		SubBuckets:     2,
		TopKCapacity:   8,
		CMSDepth:       4,
		CMSWidth:       1 << 15,
	})
	base := time.Date(2026, 3, 1, 0, 0, 0, 0, time.UTC)

	w.ObserveAt("a", 100, base.Add(100*time.Millisecond))               // q0 -> slot0
	w.ObserveAt("b", 100, base.Add(1*time.Second+100*time.Millisecond)) // q1 -> slot1

	before := w.TopKAt(10, base.Add(1*time.Second+500*time.Millisecond))
	if !containsKey(before, "a") || !containsKey(before, "b") {
		t.Fatalf("q1 window should contain a and b: %+v", before)
	}

	// q2 wraps slot0 and evicts q0 (a) in a single precise rotation.
	w.ObserveAt("c", 100, base.Add(2*time.Second+100*time.Millisecond))
	after := w.TopKAt(10, base.Add(2*time.Second+500*time.Millisecond))
	if containsKey(after, "a") {
		t.Fatalf("a should be evicted at q2: %+v", after)
	}
	if !containsKey(after, "b") || !containsKey(after, "c") {
		t.Fatalf("q2 window should contain b and c: %+v", after)
	}
	wantPeriod2 := w.interval(base.Add(2*time.Second + 100*time.Millisecond))
	if w.ring[0].period != wantPeriod2 || w.ring[0].ss.Size() != 1 {
		t.Fatalf("slot0 state wrong: period=%d want=%d size=%d", w.ring[0].period, wantPeriod2, w.ring[0].ss.Size())
	}

	// Advance to q3: the q1 slot (b) is purged and the current slot is reset.
	w.Advance(base.Add(3*time.Second + 100*time.Millisecond))
	onlyC := w.TopKAt(10, base.Add(3*time.Second+500*time.Millisecond))
	if len(onlyC) != 1 || onlyC[0].Key != "c" {
		t.Fatalf("after Advance purge expected only c, got %+v", onlyC)
	}
}

// TestSlidingWindow_ZipfGlobalTopK runs a high-skew Zipf stream spread over
// all W sub-buckets and checks global Top-K recall plus fused bounds.
func TestSlidingWindow_ZipfGlobalTopK(t *testing.T) {
	const W = 8
	events := zipfRankStream(909, 200, 160000, 1.25)
	exact := exactCounts(events)
	base := time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)

	w := NewSlidingWindow(WindowConfig{
		WindowDuration: W * time.Second,
		SubBuckets:     W,
		TopKCapacity:   24,
		CMSDepth:       4,
		CMSWidth:       1 << 14,
		Conservative:   true,
	})
	for i, e := range events {
		q := i % W
		offset := time.Duration((i*7)%900) * time.Millisecond
		w.ObserveAt(e.key, e.w, windowTime(base, q, offset))
	}
	queryAt := base.Add(W*time.Second - time.Millisecond)
	got := w.TopKAt(10, queryAt)
	wantTop := sortedExactTop(exact, 10)

	gotKeys := map[string]bool{}
	for _, item := range got {
		gotKeys[item.Key] = true
		trueCount := exact[item.Key]
		if item.Count < trueCount {
			t.Fatalf("window upper bound violated for %s: count=%d true=%d", item.Key, item.Count, trueCount)
		}
		if item.Lower > trueCount {
			t.Fatalf("window lower bound violated for %s: lower=%d true=%d", item.Key, item.Lower, trueCount)
		}
		t.Logf("rank %2d key=%-10s count=%8d lower=%8d true=%8d",
			keyIndex(got, item.Key)+1, item.Key, item.Count, item.Lower, trueCount)
	}

	recalled := 0
	for _, key := range wantTop {
		if gotKeys[key] {
			recalled++
		}
	}
	t.Logf("window Zipf top-10 recall: %d/10; rank1=%s want=%s", recalled, got[0].Key, wantTop[0])
	if recalled < 8 {
		t.Fatalf("global Top-K recall too low: %d/10", recalled)
	}
	if got[0].Key != wantTop[0] {
		t.Fatalf("window rank1=%s, want %s", got[0].Key, wantTop[0])
	}

	// Window-level guaranteed heavy-hitter classification uses the fused Lower.
	guaranteed := w.GuaranteedHeavyHitters(20000)
	if !containsKey(guaranteed, wantTop[0]) {
		t.Fatalf("window dominant %s not guaranteed at 20000: %+v", wantTop[0], guaranteed)
	}
	if candidates := w.TopKAt(10, queryAt); len(candidates) != 10 {
		t.Fatalf("TopKAt(10) returned %d items", len(candidates))
	}

	// FrequencyAt must agree with a cloned merged CMS.
	if f := w.FrequencyAt(wantTop[0], queryAt); f != w.MergedCMS().Estimate(wantTop[0]) {
		t.Fatalf("FrequencyAt=%d disagrees with MergedCMS estimate=%d", f, w.MergedCMS().Estimate(wantTop[0]))
	}
	if mem := w.MemoryBytes(); mem > 64<<20 {
		t.Fatalf("window memory %d bytes exceeds 64MiB test budget", mem)
	}
}

// TestSlidingWindow_Interpolation checks rate projection of the partial newest
// sub-bucket: an observation halfway through the interval extrapolates to ~2x.
func TestSlidingWindow_Interpolation(t *testing.T) {
	w := NewSlidingWindow(WindowConfig{
		WindowDuration: 4 * time.Second,
		SubBuckets:     4,
		TopKCapacity:   8,
		CMSDepth:       4,
		CMSWidth:       1 << 16,
	})
	base := time.Date(2026, 7, 7, 0, 0, 0, 0, time.UTC)
	mid := base.Add(500 * time.Millisecond) // q0, half of the 1s sub-bucket
	w.ObserveAt("rate-key", 100, mid)

	exact := w.TopKAt(5, mid)
	if !containsKey(exact, "rate-key") || exact[0].Count != 100 {
		t.Fatalf("exact aggregation at mid interval = %+v", exact)
	}
	projected := w.TopKInterpolated(5, mid)
	idx := keyIndex(projected, "rate-key")
	if idx < 0 {
		t.Fatalf("interpolated result missing rate-key: %+v", projected)
	}
	if projected[idx].Count < 190 || projected[idx].Count > 210 {
		t.Fatalf("interpolated count=%d, want ~200", projected[idx].Count)
	}
}

// TestSlidingWindow_EmptyAndDefaults guards zero-value configuration behavior.
func TestSlidingWindow_EmptyAndDefaults(t *testing.T) {
	w := NewSlidingWindow(WindowConfig{})
	if w.SubBuckets() != 8 || w.Step() != time.Second*10/8 {
		t.Fatalf("defaults wrong: W=%d step=%v", w.SubBuckets(), w.Step())
	}
	if got := w.TopK(10); got != nil {
		t.Fatalf("empty window TopK = %v, want nil", got)
	}
	if w.Frequency("x") != 0 || w.ActiveSubBuckets() != 0 {
		t.Fatal("empty window should report zero activity")
	}
	if merged := w.MergedCMS(); merged == nil || merged.Depth() != 4 {
		t.Fatal("empty-window MergedCMS should return a usable empty sketch")
	}
	if gh := w.GuaranteedHeavyHitters(1); gh != nil {
		t.Fatalf("empty window guaranteed list = %v, want nil", gh)
	}
	w.Observe("anything")
	if w.TopK(1)[0].Key != "anything" {
		t.Fatal("default window failed to record observation")
	}
}
