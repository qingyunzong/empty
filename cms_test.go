package hotkey

import (
	"reflect"
	"strconv"
	"testing"
	"time"
)

// TestCMS_NoUnderestimate verifies the core invariant Estimate(x) >= true(x)
// for every observed key under both update modes, with collision-heavy small
// widths and weighted skewed streams.
func TestCMS_NoUnderestimate(t *testing.T) {
	events := zipfStream(101, 2000, 200000, 1.35)
	exact := exactCounts(events)

	for _, mode := range []Mode{ModeStandard, ModeConservative} {
		name := "standard"
		if mode == ModeConservative {
			name = "conservative"
		}
		sk := NewCountMinWithMode(5, 256, mode)
		replayCMS(events, sk)

		if sk.Total() != totalWeight(events) {
			t.Fatalf("%s: total mass = %d, want %d", name, sk.Total(), totalWeight(events))
		}
		for key, trueCount := range exact {
			est := sk.Estimate(key)
			if est < trueCount {
				t.Fatalf("%s: underestimate for %s: est=%d true=%d", name, key, est, trueCount)
			}
		}
		// Queries for unseen keys must not panic and return a sound value.
		for i := 0; i < 50; i++ {
			_ = sk.Estimate("never-seen-key-" + itoa(i))
		}
	}
}

// TestConservative_CellwiseDominance verifies the mechanism-level property that
// replaying the same stream into standard and conservative sketches leaves
// every conservative counter no larger than its standard counterpart. Together
// with the no-underestimate invariant this proves CU tightens every query.
func TestConservative_CellwiseDominance(t *testing.T) {
	events := zipfStream(202, 1500, 120000, 1.25)
	std := NewCountMinSketch(4, 512)
	cu := NewConservativeCountMinSketch(4, 512)
	for _, e := range events {
		std.UpdateN(e.key, e.w)
		cu.UpdateN(e.key, e.w)
	}
	for row := 0; row < std.Depth(); row++ {
		for col := 0; col < std.Width(); col++ {
			if cu.counts[row][col] > std.counts[row][col] {
				t.Fatalf("CU cell (%d,%d)=%d exceeds standard=%d", row, col, cu.counts[row][col], std.counts[row][col])
			}
		}
	}
	for key := range exactCounts(events) {
		if cu.Estimate(key) > std.Estimate(key) {
			t.Fatalf("CU estimate for %s exceeds standard estimate", key)
		}
	}
}

// TestConservative_AccuracyAdvantage checks that Conservative Update
// significantly cuts mean relative error versus the classic update on a
// high-skew stream with a tight memory budget.
func TestConservative_AccuracyAdvantage(t *testing.T) {
	events := zipfStream(303, 3000, 300000, 1.5)
	exact := exactCounts(events)

	std := NewCountMinSketch(4, 1024)
	cu := NewConservativeCountMinSketch(4, 1024)
	replayCMS(events, std)
	replayCMS(events, cu)

	stdMean, stdW, n := relErrorStats(std, exact, 50)
	cuMean, cuW, _ := relErrorStats(cu, exact, 50)
	t.Logf("evaluated=%d keys (true>=50)", n)
	t.Logf("standard   meanRel=%.4f weightedL1=%.4f", stdMean, stdW)
	t.Logf("conservative meanRel=%.4f weightedL1=%.4f", cuMean, cuW)

	if n < 50 {
		t.Fatalf("too few evaluated keys: %d", n)
	}
	if cuMean >= stdMean {
		t.Fatalf("CU mean relative error %.4f not below standard %.4f", cuMean, stdMean)
	}
	if cuMean > stdMean*0.7 {
		t.Fatalf("CU improvement not significant: cu=%.4f std=%.4f ratio=%.2f", cuMean, stdMean, cuMean/stdMean)
	}
	if cuW > stdW*0.8 {
		t.Fatalf("CU weighted L1 %.4f not significantly below standard %.4f", cuW, stdW)
	}
}

// TestCountMeanMin_Denoise checks the CMM query is capped by the sound CM
// minimum and is closer to the truth for hot keys under collision pressure.
func TestCountMeanMin_Denoise(t *testing.T) {
	events := zipfStream(404, 1200, 180000, 1.55)
	exact := exactCounts(events)
	sk := NewCountMinSketch(5, 512)
	replayCMS(events, sk)

	top := sortedExactTop(exact, 20)
	cmRelSum, cmmRelSum := 0.0, 0.0
	for _, key := range top {
		trueCount := exact[key]
		cm := float64(sk.Estimate(key))
		cmm := sk.CountMeanMin(key)
		if cmm > cm+1e-9 {
			t.Fatalf("%s: CMM %.3f exceeds CM min %.3f (cap violated)", key, cmm, cm)
		}
		cmRelSum += absFloat(cm-float64(trueCount)) / float64(trueCount)
		cmmRelSum += absFloat(cmm-float64(trueCount)) / float64(trueCount)
		t.Logf("%s true=%d cm=%.0f cmm=%.2f", key, trueCount, cm, cmm)
	}
	cmMean := cmRelSum / float64(len(top))
	cmmMean := cmmRelSum / float64(len(top))
	t.Logf("top20 mean relative error: CM=%.4f CMM=%.4f", cmMean, cmmMean)
	if cmmMean >= cmMean {
		t.Fatalf("CMM did not reduce top-key relative error: cmm=%.4f cm=%.4f", cmmMean, cmMean)
	}
}

// TestCMS_MergeExact simulates independent nodes holding disjoint shards and
// verifies exact counter-wise merge against a monolithic reference sketch.
func TestCMS_MergeExact(t *testing.T) {
	events := zipfStream(505, 1500, 150000, 1.3)
	const nodes = 4
	d, w := 4, 4096

	shards := make([]*CountMinSketch, nodes)
	for i := range shards {
		shards[i] = NewCountMinSketch(d, w)
	}
	for i, e := range events {
		shards[i%nodes].UpdateN(e.key, e.w)
	}

	merged := NewCountMinSketch(d, w)
	for _, shard := range shards {
		if err := merged.Merge(shard); err != nil {
			t.Fatalf("merge failed: %v", err)
		}
	}
	reference := NewCountMinSketch(d, w)
	replayCMS(events, reference)

	if !reflect.DeepEqual(merged.counts, reference.counts) {
		t.Fatal("merged standard counters differ from monolithic reference")
	}
	if merged.total != reference.total || merged.total != totalWeight(events) {
		t.Fatalf("merged total=%d reference=%d events=%d", merged.total, reference.total, totalWeight(events))
	}
	exact := exactCounts(events)
	for key, trueCount := range exact {
		if merged.Estimate(key) != reference.Estimate(key) {
			t.Fatalf("merged estimate for %s differs from reference", key)
		}
		if merged.Estimate(key) < trueCount {
			t.Fatalf("merged sketch underestimates %s", key)
		}
	}

	// Dimension mismatches must be rejected.
	if err := merged.Merge(NewCountMinSketch(d+1, w)); err != ErrDimensionMismatch {
		t.Fatalf("depth mismatch error = %v, want ErrDimensionMismatch", err)
	}
	if err := merged.Merge(NewCountMinSketch(d, w+1)); err != ErrDimensionMismatch {
		t.Fatalf("width mismatch error = %v, want ErrDimensionMismatch", err)
	}
	if err := merged.Merge(nil); err == nil {
		t.Fatal("nil merge expected error")
	}

	// Clone is independent.
	clone := merged.Clone()
	clone.Update("clone-only-key")
	if merged.Estimate("clone-only-key") != 0 {
		t.Fatal("Clone shares counter storage with original")
	}
}

// TestCMS_ConservativeMerge verifies that merging conservative shards keeps the
// no-underestimate invariant and retains the CU cellwise advantage over a
// monolithic standard sketch.
func TestCMS_ConservativeMerge(t *testing.T) {
	events := zipfStream(606, 1200, 120000, 1.4)
	const nodes = 3
	d, w := 4, 1024

	mergedCU := NewConservativeCountMinSketch(d, w)
	for node := 0; node < nodes; node++ {
		shard := NewConservativeCountMinSketch(d, w)
		for i, e := range events {
			if i%nodes == node {
				shard.UpdateN(e.key, e.w)
			}
		}
		if err := mergedCU.Merge(shard); err != nil {
			t.Fatalf("CU merge failed: %v", err)
		}
	}
	standardRef := NewCountMinSketch(d, w)
	replayCMS(events, standardRef)
	exact := exactCounts(events)

	for key, trueCount := range exact {
		cuEst := mergedCU.Estimate(key)
		stdEst := standardRef.Estimate(key)
		if cuEst < trueCount {
			t.Fatalf("merged CU underestimates %s: %d < %d", key, cuEst, trueCount)
		}
		if cuEst > stdEst {
			t.Fatalf("merged CU estimate %d for %s exceeds standard %d", cuEst, key, stdEst)
		}
	}
}

func totalWeight(events []streamEvent) uint64 {
	var total uint64
	for _, e := range events {
		total += e.w
	}
	return total
}

func itoa(i int) string {
	return strconv.Itoa(i)
}

func absFloat(x float64) float64 {
	if x < 0 {
		return -x
	}
	return x
}

func TestAccessorsAndValidation(t *testing.T) {
	std := NewCountMinSketch(3, 128)
	if std.Depth() != 3 || std.Width() != 128 || std.Mode() != ModeStandard {
		t.Fatalf("standard accessors wrong: d=%d w=%d mode=%d", std.Depth(), std.Width(), std.Mode())
	}
	cu := NewConservativeCountMinSketch(5, 256)
	if cu.Mode() != ModeConservative || cu.MemoryBytes() <= 0 || cu.Total() != 0 {
		t.Fatal("conservative accessors wrong")
	}
	cu.UpdateN("x", 7)
	if cu.Total() != 7 || cu.Estimate("x") != 7 {
		t.Fatalf("single-key CU estimate=%d total=%d", cu.Estimate("x"), cu.Total())
	}
	cloned := cu.Clone()
	cloned.Update("y")
	if cu.Estimate("y") != 0 {
		t.Fatal("Clone should be independent")
	}
	cu.Reset()
	if cu.Total() != 0 || cu.Estimate("x") != 0 {
		t.Fatal("Reset did not clear sketch")
	}

	ss := NewSpaceSaving(7)
	if ss.Capacity() != 7 || ss.Size() != 0 || ss.MemoryBytes() <= 0 {
		t.Fatal("SpaceSaving accessors wrong")
	}

	assertPanics := func(name string, fn func()) {
		t.Helper()
		defer func() {
			if recover() == nil {
				t.Fatalf("%s: expected panic", name)
			}
		}()
		fn()
	}
	assertPanics("zero depth", func() { NewCountMinSketch(0, 16) })
	assertPanics("width one", func() { NewCountMinSketch(4, 1) })
	assertPanics("zero capacity", func() { NewSpaceSaving(0) })

	w := NewSlidingWindow(WindowConfig{WindowDuration: time.Second, SubBuckets: 4})
	if w.Step() != time.Second/4 || w.SubBuckets() != 4 {
		t.Fatalf("window accessors wrong: step=%v W=%d", w.Step(), w.SubBuckets())
	}
}
