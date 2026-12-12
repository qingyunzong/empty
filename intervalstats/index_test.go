package intervalstats

import (
	"fmt"
	"math/rand"
	"sort"
	"testing"
)

// TestIndexRangeSumAgainstModel fuzzes the bucketed ordered index against a
// naive sorted-slice model: random inserts and range sums must agree.
func TestIndexRangeSumAgainstModel(t *testing.T) {
	rng := rand.New(rand.NewSource(42))
	var ix orderedIndex
	var model []string
	vals := map[string]int64{}
	var version uint64
	for step := 0; step < 20000; step++ {
		key := fmt.Sprintf("k%05d", rng.Intn(3000))
		delta := int64(rng.Intn(201) - 100)
		version++
		e := ix.getOrInsert(key)
		var last int64
		if n := len(e.hist); n > 0 {
			last = e.hist[n-1].value
		}
		e.hist = append(e.hist, versionedValue{version, last + delta})
		vals[key] = last + delta
		if _, ok := vals[key]; ok && len(model) < len(vals) {
			model = model[:0]
			for k := range vals {
				model = append(model, k)
			}
			sort.Strings(model)
		}
		if step%97 == 0 {
			lo := fmt.Sprintf("k%05d", rng.Intn(3000))
			hi := fmt.Sprintf("k%05d", rng.Intn(3000))
			if hi < lo {
				lo, hi = hi, lo
			}
			var want int64
			i := sort.SearchStrings(model, lo)
			for ; i < len(model) && model[i] < hi; i++ {
				want += vals[model[i]]
			}
			if got := ix.rangeSum(version, lo, hi, true); got != want {
				t.Fatalf("rangeSum(%q,%q) = %d, want %d", lo, hi, got, want)
			}
		}
	}
}

// TestValueAtHistory verifies per-key versioned reads across the full
// history and after pruning.
func TestValueAtHistory(t *testing.T) {
	e := &keyEntry{key: "a"}
	deltas := []int64{5, -2, 7, 1}
	var cum int64
	for i, d := range deltas {
		cum += d
		e.hist = append(e.hist, versionedValue{uint64(i + 1), cum})
	}
	cases := []struct {
		v    uint64
		want int64
	}{{0, 0}, {1, 5}, {2, 3}, {3, 10}, {4, 11}, {5, 11}, {100, 11}}
	for _, c := range cases {
		if got := e.valueAt(c.v); got != c.want {
			t.Fatalf("valueAt(%d) = %d, want %d", c.v, got, c.want)
		}
	}
	e.prune(3)
	// Versions below the floor resolve to the floor value; at/above stay exact.
	for _, c := range []struct {
		v    uint64
		want int64
	}{{3, 10}, {4, 11}, {100, 11}} {
		if got := e.valueAt(c.v); got != c.want {
			t.Fatalf("after prune valueAt(%d) = %d, want %d", c.v, got, c.want)
		}
	}
	if len(e.hist) != 3 { // floor entry (v2) + v3 + v4
		t.Fatalf("hist len after prune = %d, want 3", len(e.hist))
	}
}
