package hotkey

import (
	"math"
	"math/rand"
	"sort"
	"strconv"
)

type streamEvent struct {
	key string
	w   uint64
}

func testKey(i int) string {
	return "key-" + strconv.Itoa(i)
}

// zipfStream generates a deterministic skewed stream. Key indices are drawn as
// floor(nKeys * u^alpha); alpha > 1 concentrates mass on the lowest indices
// (the Zipf-like hot end). A small fraction of events carry weight 2 to
// exercise weighted updates.
func zipfStream(seed int64, nKeys, nEvents int, alpha float64) []streamEvent {
	r := rand.New(rand.NewSource(seed))
	events := make([]streamEvent, nEvents)
	for i := 0; i < nEvents; i++ {
		u := r.Float64()
		idx := int(float64(nKeys) * math.Pow(u, alpha))
		if idx < 0 {
			idx = 0
		}
		if idx >= nKeys {
			idx = nKeys - 1
		}
		w := uint64(1)
		if r.Intn(20) == 0 {
			w = 2
		}
		events[i] = streamEvent{key: testKey(idx), w: w}
	}
	return events
}

func uniformStream(seed int64, nKeys, nEvents int) []streamEvent {
	r := rand.New(rand.NewSource(seed))
	events := make([]streamEvent, nEvents)
	for i := 0; i < nEvents; i++ {
		events[i] = streamEvent{key: testKey(r.Intn(nKeys)), w: 1}
	}
	return events
}

// zipfRankStream generates a true Zipf-rank stream: zero-based rank r is drawn
// with probability proportional to (r+1)^(-exponent) via an inverse-CDF
// search. Exponents around 1.0-1.5 produce the heavy-head regime required
// for Top-K recall tests.
func zipfRankStream(seed int64, nKeys, nEvents int, exponent float64) []streamEvent {
	cdf := make([]float64, nKeys)
	var normalization float64
	for rank := 1; rank <= nKeys; rank++ {
		normalization += math.Pow(float64(rank), -exponent)
		cdf[rank-1] = normalization
	}
	for i := range cdf {
		cdf[i] /= normalization
	}
	rng := rand.New(rand.NewSource(seed))
	events := make([]streamEvent, nEvents)
	for i := 0; i < nEvents; i++ {
		u := rng.Float64()
		idx := sort.Search(nKeys, func(j int) bool { return cdf[j] >= u })
		if idx >= nKeys {
			idx = nKeys - 1
		}
		weight := uint64(1)
		if rng.Intn(20) == 0 {
			weight = 2
		}
		events[i] = streamEvent{key: testKey(idx), w: weight}
	}
	return events
}

func exactCounts(events []streamEvent) map[string]uint64 {
	exact := make(map[string]uint64, len(events))
	for _, e := range events {
		exact[e.key] += e.w
	}
	return exact
}

func replayCMS(events []streamEvent, sk *CountMinSketch) {
	for _, e := range events {
		sk.UpdateN(e.key, e.w)
	}
}

// relErrorStats reports mean relative error over keys whose true count is at
// least minCount, plus the mass-weighted L1 relative error.
func relErrorStats(sk *CountMinSketch, exact map[string]uint64, minCount uint64) (meanRel, weightedL1 float64, evaluated int) {
	relSum := 0.0
	var absSum, trueSum uint64
	for key, trueCount := range exact {
		if trueCount < minCount {
			continue
		}
		est := sk.Estimate(key)
		diff := est - trueCount
		if est < trueCount {
			diff = trueCount - est
		}
		relSum += float64(diff) / float64(trueCount)
		absSum += diff
		trueSum += trueCount
		evaluated++
	}
	if evaluated > 0 {
		meanRel = relSum / float64(evaluated)
	}
	if trueSum > 0 {
		weightedL1 = float64(absSum) / float64(trueSum)
	}
	return meanRel, weightedL1, evaluated
}

func sortedExactTop(exact map[string]uint64, k int) []string {
	type kv struct {
		key   string
		count uint64
	}
	all := make([]kv, 0, len(exact))
	for key, count := range exact {
		all = append(all, kv{key, count})
	}
	// insertion-free sort via the standard sort package is fine in tests.
	for i := 0; i < len(all); i++ {
		for j := i + 1; j < len(all); j++ {
			if all[j].count > all[i].count ||
				(all[j].count == all[i].count && all[j].key < all[i].key) {
				all[i], all[j] = all[j], all[i]
			}
		}
	}
	if k > len(all) {
		k = len(all)
	}
	out := make([]string, k)
	for i := 0; i < k; i++ {
		out[i] = all[i].key
	}
	return out
}

func containsKey(items []HotItem, key string) bool {
	for _, item := range items {
		if item.Key == key {
			return true
		}
	}
	return false
}

func keyIndex(items []HotItem, key string) int {
	for i, item := range items {
		if item.Key == key {
			return i
		}
	}
	return -1
}
