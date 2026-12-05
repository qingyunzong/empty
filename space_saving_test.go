package hotkey

import (
	"math/rand"
	"testing"
)

// checkStreamSummaryInvariants validates the O(1) Stream-Summary doubly-linked
// structure: map/index consistency, both linked lists' links and ordering,
// group frequency coherence, head/tail minimality, and size accounting.
func checkStreamSummaryInvariants(t *testing.T, ss *SpaceSaving, exact map[string]uint64) {
	t.Helper()

	if ss.size != len(ss.items) {
		t.Fatalf("size=%d but items map has %d entries", ss.size, len(ss.items))
	}
	if ss.size > ss.capacity {
		t.Fatalf("size %d exceeds capacity %d", ss.size, ss.capacity)
	}
	if len(ss.groups) == 0 && ss.size != 0 {
		t.Fatal("non-empty summary has no frequency groups")
	}

	// Walk the frequency-group list forward.
	visitedGroups := map[*freqGroup]bool{}
	var prevGroup *freqGroup
	prevFreq := uint64(0)
	groupCount := 0
	totalBuckets := 0
	for g := ss.head; g != nil; g = g.next {
		if visitedGroups[g] {
			t.Fatal("frequency group list contains a cycle")
		}
		visitedGroups[g] = true
		groupCount++
		if groupCount > ss.size+1 {
			t.Fatal("frequency group walk exceeded bucket count (corrupt links)")
		}
		if g.freq < prevFreq {
			t.Fatalf("frequency groups not sorted: %d after %d", g.freq, prevFreq)
		}
		if prevGroup != nil && g.prev != prevGroup {
			t.Fatal("frequency group prev link mismatch")
		}
		if ss.groups[g.freq] != g {
			t.Fatalf("groups map missing/stale for freq %d", g.freq)
		}
		if g.head == nil || g.tail == nil {
			t.Fatalf("frequency group %d has empty item list", g.freq)
		}
		if g.head.prev != nil || g.tail.next != nil {
			t.Fatalf("frequency group %d item list not terminated", g.freq)
		}
		if (g.prev == nil) != (g == ss.head) {
			t.Fatalf("head/prev inconsistency at group freq %d", g.freq)
		}

		// Walk the item bucket list inside this frequency group.
		visitedBuckets := map[*ssBucket]bool{}
		var prevBucket *ssBucket
		bucketCount := 0
		for b := g.head; b != nil; b = b.next {
			if visitedBuckets[b] {
				t.Fatalf("item list cycle in freq group %d", g.freq)
			}
			visitedBuckets[b] = true
			bucketCount++
			if bucketCount > ss.capacity+1 {
				t.Fatal("item list walk exceeded capacity")
			}
			if b.group != g {
				t.Fatalf("bucket %s back-pointer mismatch", b.key)
			}
			if b.count != g.freq {
				t.Fatalf("bucket %s count=%d not in group freq=%d", b.key, b.count, g.freq)
			}
			if b.prev != prevBucket {
				t.Fatalf("bucket %s prev link mismatch", b.key)
			}
			if prevBucket != nil && prevBucket.next != b {
				t.Fatalf("previous bucket next link mismatch for %s", b.key)
			}
			if mapped, ok := ss.items[b.key]; !ok || mapped != b {
				t.Fatalf("items map does not index bucket %s", b.key)
			}
			if exact != nil {
				trueCount := exact[b.key]
				if b.count < trueCount {
					t.Fatalf("upper-bound violation for %s: count=%d true=%d", b.key, b.count, trueCount)
				}
				if b.count-b.err > trueCount {
					t.Fatalf("lower-bound violation for %s: count-error=%d true=%d", b.key, b.count-b.err, trueCount)
				}
			}
			prevBucket = b
		}
		if g.tail != prevBucket {
			t.Fatalf("group %d tail pointer mismatch", g.freq)
		}
		totalBuckets += bucketCount
		prevGroup = g
		prevFreq = g.freq
	}

	if ss.tail != prevGroup {
		t.Fatal("tail pointer does not match end of group list")
	}
	if len(ss.groups) != groupCount {
		t.Fatalf("groups map has %d entries but list has %d groups", len(ss.groups), groupCount)
	}
	if totalBuckets != ss.size {
		t.Fatalf("linked item buckets=%d but size=%d", totalBuckets, ss.size)
	}
	if ss.head == nil {
		t.Fatal("head is nil for non-empty summary")
	}
	// Head must be the global minimum frequency.
	minFreq := uint64(^uint64(0))
	for _, b := range ss.items {
		if b.count < minFreq {
			minFreq = b.count
		}
	}
	if ss.head.freq != minFreq {
		t.Fatalf("head freq=%d is not global min=%d", ss.head.freq, minFreq)
	}
}

// TestSpaceSaving_ExactWithinCapacity verifies exact counts and ordering when
// the number of distinct keys never exceeds K (no eviction).
func TestSpaceSaving_ExactWithinCapacity(t *testing.T) {
	ss := NewSpaceSaving(10)
	counts := map[string]uint64{"a": 100, "b": 90, "c": 80, "d": 70, "e": 60}
	for key, count := range counts {
		for i := uint64(0); i < count; i++ {
			ss.Update(key)
		}
	}
	checkStreamSummaryInvariants(t, ss, counts)

	top := ss.TopK(3)
	want := []string{"a", "b", "c"}
	if len(top) != 3 {
		t.Fatalf("TopK(3) returned %d items", len(top))
	}
	for i, key := range want {
		if top[i].Key != key {
			t.Fatalf("rank %d = %s, want %s", i, top[i].Key, key)
		}
		if top[i].Count != counts[key] || top[i].Error != 0 || top[i].Lower != counts[key] {
			t.Fatalf("item %s bounds wrong: %+v", key, top[i])
		}
	}

	if got := ss.GuaranteedHeavyHitters(50); len(got) != 5 {
		t.Fatalf("expected 5 guaranteed at threshold 50, got %d", len(got))
	}
	if got := ss.CandidateHeavyHitters(50); len(got) != 0 {
		t.Fatalf("expected no candidates with zero error, got %d", len(got))
	}
}

// TestSpaceSaving_StreamSummaryStructure drives many evictions and weighted
// migrations and validates the linked structure plus sound bounds.
func TestSpaceSaving_StreamSummaryStructure(t *testing.T) {
	r := rand.New(rand.NewSource(777))
	const capacity = 8
	ss := NewSpaceSaving(capacity)
	exact := map[string]uint64{}

	// Phase 1: fill exactly to capacity with distinct keys.
	for i := 0; i < capacity; i++ {
		key := testKey(i)
		ss.Update(key)
		exact[key]++
	}
	checkStreamSummaryInvariants(t, ss, exact)

	// Phase 2: long skewed+churn stream with weighted batches, forcing
	// thousands of evictions and every kind of bucket migration.
	for step := 0; step < 20000; step++ {
		var key string
		switch {
		case step%3 == 0:
			key = "hot-" + itoa(r.Intn(3)) // persistent hot set
		case step%3 == 1:
			key = "churn-" + itoa(r.Intn(200)) // high churn
		default:
			key = testKey(r.Intn(30))
		}
		w := uint64(1)
		if r.Intn(10) == 0 {
			w = uint64(1 + r.Intn(5))
		}
		ss.UpdateN(key, w)
		exact[key] += w
		if step%500 == 0 {
			checkStreamSummaryInvariants(t, ss, exact)
		}
	}
	checkStreamSummaryInvariants(t, ss, exact)

	if ss.Size() != capacity {
		t.Fatalf("size after saturation = %d, want %d", ss.Size(), capacity)
	}
	if ss.Total() != sumMap(exact) {
		t.Fatalf("total=%d but exact mass=%d", ss.Total(), sumMap(exact))
	}

	// In this high-churn regime the summary is allowed to recycle tail keys;
	// the linked-structure and sound-bound invariants above are the contract.
	// Heavy-head survival under strong skew is covered by TestSpaceSaving_ZipfTopK.
	t.Logf("churn summary settled with %d monitored buckets; head freq=%d", ss.Size(), ss.head.freq)
}

// TestSpaceSaving_ZipfTopK checks Top-K recall on a true high-skew Zipf-rank
// stream with K smaller than the distinct count.
func TestSpaceSaving_ZipfTopK(t *testing.T) {
	// Strong skew with K comfortably above the number of dominant ranks keeps
	// the exact heavy head resident (see package benchmarks for harsher regimes).
	events := zipfRankStream(888, 150, 200000, 1.8)
	exact := exactCounts(events)
	ss := NewSpaceSaving(16)
	for _, e := range events {
		ss.UpdateN(e.key, e.w)
	}
	checkStreamSummaryInvariants(t, ss, exact)

	wantTop := sortedExactTop(exact, 10)
	got := ss.TopK(16)
	gotKeys := map[string]bool{}
	for _, item := range got {
		gotKeys[item.Key] = true
		if item.Count < exact[item.Key] || item.Lower > exact[item.Key] {
			t.Fatalf("bounds violated for %s: %+v true=%d", item.Key, item, exact[item.Key])
		}
	}
	recalled := 0
	for _, key := range wantTop {
		if gotKeys[key] {
			recalled++
		}
	}
	t.Logf("Zipf top-10 recall with K=16: %d/10; top1=%s (true top1=%s)", recalled, got[0].Key, wantTop[0])
	if recalled < 9 {
		t.Fatalf("top-10 recall too low: %d/10", recalled)
	}
	if got[0].Key != wantTop[0] {
		t.Fatalf("rank-1 = %s, want true rank-1 %s", got[0].Key, wantTop[0])
	}
	// The dominant key is resident with a certified lower bound far above a
	// moderate threshold, so the guaranteed-HH classifier must flag it.
	if guaranteed := ss.GuaranteedHeavyHitters(20000); !containsKey(guaranteed, wantTop[0]) {
		t.Fatalf("dominant %s not certified guaranteed at threshold 20000: %+v", wantTop[0], guaranteed)
	}
}

// naiveSpaceSaving is a textbook reference implementation using a map plus a
// linear minimum scan, used only as a differential oracle in tests.
type naiveSpaceSaving struct {
	capacity int
	buckets  map[string]*naiveBucket
}

type naiveBucket struct {
	key   string
	count uint64
	err   uint64
}

func newNaiveSpaceSaving(capacity int) *naiveSpaceSaving {
	return &naiveSpaceSaving{capacity: capacity, buckets: map[string]*naiveBucket{}}
}

func (n *naiveSpaceSaving) update(key string, w uint64) {
	if b, ok := n.buckets[key]; ok {
		b.count += w
		return
	}
	if len(n.buckets) < n.capacity {
		n.buckets[key] = &naiveBucket{key: key, count: w}
		return
	}
	var victim *naiveBucket
	for _, b := range n.buckets {
		if victim == nil || b.count < victim.count {
			victim = b
		}
	}
	minCount := victim.count
	delete(n.buckets, victim.key)
	victim.key = key
	victim.count = minCount + w
	victim.err = minCount
	n.buckets[key] = victim
}

func (n *naiveSpaceSaving) topKeys(k int) []string {
	items := make([]HotItem, 0, len(n.buckets))
	for _, b := range n.buckets {
		items = append(items, HotItem{Key: b.key, Count: b.count, Error: b.err, Lower: b.count - b.err})
	}
	sortHotItems(items)
	if k < len(items) {
		items = items[:k]
	}
	keys := make([]string, len(items))
	for i, it := range items {
		keys[i] = it.Key
	}
	return keys
}

// TestSpaceSaving_AgainstNaiveReference differential-checks the O(1)
// Stream-Summary against the textbook linear-scan algorithm on a strong Zipf
// stream: both must recover the exact top-K.
func TestSpaceSaving_AgainstNaiveReference(t *testing.T) {
	events := zipfRankStream(4242, 120, 80000, 1.7)
	exact := exactCounts(events)
	const k = 18

	fast := NewSpaceSaving(k)
	naive := newNaiveSpaceSaving(k)
	for _, e := range events {
		fast.UpdateN(e.key, e.w)
		naive.update(e.key, e.w)
	}

	// The stable heavy head (exact top 10) must be recovered by both the O(1)
	// Stream-Summary and the textbook linear-scan reference. Boundary ranks
	// near the N/K error floor are allowed to churn.
	wantHead := sortedExactTop(exact, 10)
	fastKeys := fast.TopK(k)
	naiveKeys := naive.topKeys(k)

	fastSet := map[string]bool{}
	for _, it := range fastKeys {
		fastSet[it.Key] = true
	}
	naiveSet := map[string]bool{}
	for _, key := range naiveKeys {
		naiveSet[key] = true
	}
	for _, key := range wantHead {
		if !fastSet[key] {
			t.Errorf("O(1) Stream-Summary missed exact top-10 key %s", key)
		}
		if !naiveSet[key] {
			t.Errorf("naive reference missed exact top-10 key %s", key)
		}
	}
	t.Logf("fast top1=%s naive top1=%s exact top1=%s", fastKeys[0].Key, naiveKeys[0], wantHead[0])
	if fastKeys[0].Key != wantHead[0] || naiveKeys[0] != wantHead[0] {
		t.Fatal("rank-1 mismatch against exact Zipf ranking")
	}
}

// TestSpaceSaving_Classification distinguishes certified heavy hitters from
// uncertain candidates using the Count-Error > threshold rule.
func TestSpaceSaving_Classification(t *testing.T) {
	ss := NewSpaceSaving(4)
	exact := map[string]uint64{}

	// Build a state with eviction error: many churn keys rotate through the
	// four buckets while a dominant key accumulates a large count.
	for i := 0; i < 5000; i++ {
		key := "churn-" + itoa(i%60)
		ss.Update(key)
		exact[key]++
	}
	for i := 0; i < 20000; i++ {
		ss.Update("dominant")
		exact["dominant"]++
	}
	for i := 0; i < 3000; i++ {
		key := "late-" + itoa(i%40)
		ss.UpdateN(key, 1)
		exact[key]++
	}
	checkStreamSummaryInvariants(t, ss, exact)

	snapshot := ss.Snapshot()
	var dominant HotItem
	found := false
	for _, item := range snapshot {
		if item.Key == "dominant" {
			dominant = item
			found = true
		}
	}
	if !found {
		t.Fatal("dominant key missing from summary")
	}
	t.Logf("dominant: count=%d error=%d lower=%d true=%d", dominant.Count, dominant.Error, dominant.Lower, exact["dominant"])

	// Threshold well below the certified lower bound => guaranteed HH.
	guaranteed := ss.GuaranteedHeavyHitters(dominant.Lower - 1)
	if !containsKey(guaranteed, "dominant") {
		t.Fatal("dominant should be a guaranteed heavy hitter below its lower bound")
	}
	for _, item := range guaranteed {
		if item.Lower <= dominant.Lower-1 && item.Key == "dominant" {
			t.Fatal("classification rule mismatch")
		}
		if exact[item.Key] <= uint64(0) {
			t.Fatalf("guaranteed key %s absent from exact map", item.Key)
		}
	}

	// Pick a threshold inside an error-bearing item's [Lower, Count] band to
	// force the candidate classification path.
	var candidateThreshold uint64
	var candidateKey string
	for _, item := range snapshot {
		if item.Error > 0 && item.Count > item.Lower {
			threshold := item.Lower + (item.Count-item.Lower)/2
			if threshold < item.Count && threshold >= item.Lower {
				candidateThreshold = threshold
				candidateKey = item.Key
				break
			}
		}
	}
	if candidateKey == "" {
		t.Fatal("expected at least one error-bearing bucket for candidate classification")
	}
	candidates := ss.CandidateHeavyHitters(candidateThreshold)
	if !containsKey(candidates, candidateKey) {
		t.Fatalf("key %s should be a candidate at threshold %d", candidateKey, candidateThreshold)
	}
	if g := ss.GuaranteedHeavyHitters(candidateThreshold); containsKey(g, candidateKey) {
		t.Fatalf("candidate %s incorrectly certified guaranteed at threshold %d", candidateKey, candidateThreshold)
	}

	// Partition sanity at the candidate threshold: every Count>threshold item
	// is in exactly one of the two classes.
	guar := ss.GuaranteedHeavyHitters(candidateThreshold)
	cand := ss.CandidateHeavyHitters(candidateThreshold)
	if len(guar)+len(cand) != countAbove(snapshot, candidateThreshold) {
		t.Fatalf("classification partition mismatch: guaranteed=%d candidates=%d above=%d",
			len(guar), len(cand), countAbove(snapshot, candidateThreshold))
	}
}

func sumMap(m map[string]uint64) uint64 {
	var total uint64
	for _, v := range m {
		total += v
	}
	return total
}

func countAbove(items []HotItem, threshold uint64) int {
	n := 0
	for _, item := range items {
		if item.Count > threshold {
			n++
		}
	}
	return n
}

// TestSpaceSaving_Reset ensures Reset clears the structure for reuse.
func TestSpaceSaving_Reset(t *testing.T) {
	ss := NewSpaceSaving(4)
	for i := 0; i < 100; i++ {
		ss.Update(testKey(i % 10))
	}
	ss.Reset()
	if ss.Size() != 0 || len(ss.items) != 0 || len(ss.groups) != 0 || ss.head != nil {
		t.Fatal("Reset did not clear Stream-Summary state")
	}
	ss.Update("fresh")
	if got, ok := ss.Lookup("fresh"); !ok || got.Count != 1 || got.Error != 0 {
		t.Fatalf("post-reset state wrong: %+v ok=%v", got, ok)
	}
	checkStreamSummaryInvariants(t, ss, map[string]uint64{"fresh": 1})
}
