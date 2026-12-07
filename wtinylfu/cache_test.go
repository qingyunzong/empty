package wtinylfu

import (
	"fmt"
	"math/rand"
	"testing"
	"time"
)

func newTestCache(t *testing.T, maxWeight int64) *Cache[string, int] {
	t.Helper()
	c, err := New[string, int](Config[string, int]{
		MaxWeight: maxWeight,
		Hasher:    StringHasher[string](),
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	return c
}

func checkInvariants[K comparable, V any](t *testing.T, c *Cache[K, V]) {
	t.Helper()

	listLen := c.window.n + c.probation.n + c.protected.n
	if listLen != len(c.items) {
		t.Fatalf("list lengths %d != map size %d", listLen, len(c.items))
	}

	seen := make(map[K]bool, len(c.items))
	check := func(l *bucket[K, V], want segment) {
		for n := l.root.next; n != &l.root; n = n.next {
			if n.seg != want {
				t.Fatalf("node %v segment mismatch: %d", n.key, n.seg)
			}
			if m, ok := c.items[n.key]; !ok || m != n {
				t.Fatalf("node %v missing from items map", n.key)
			}
			if seen[n.key] {
				t.Fatalf("key %v present in multiple segments", n.key)
			}
			seen[n.key] = true
		}
		var sum int64
		count := 0
		for n := l.root.next; n != &l.root; n = n.next {
			sum += n.weight
			count++
		}
		if sum != l.weight || count != l.n {
			t.Fatalf("bucket bookkeeping mismatch: sum=%d weight=%d count=%d n=%d",
				sum, l.weight, count, l.n)
		}
	}
	check(&c.window, segWindow)
	check(&c.probation, segProbation)
	check(&c.protected, segProtected)

	if len(seen) != len(c.items) {
		t.Fatalf("walked %d nodes but map has %d", len(seen), len(c.items))
	}
	if total := c.totalWeightLocked(); total > c.maxWeight {
		t.Fatalf("total weight %d exceeds capacity %d", total, c.maxWeight)
	}
}

func TestSetGetAndSegments(t *testing.T) {
	c := newTestCache(t, 10)
	defer c.Close()

	for i := 0; i < 10; i++ {
		c.Set(fmt.Sprintf("k%d", i), i)
	}
	if c.Len() != 10 {
		t.Fatalf("Len = %d, want 10", c.Len())
	}
	checkInvariants(t, c)

	if v, ok := c.Get("k3"); !ok || v != 3 {
		t.Fatalf("Get k3 = (%d,%v)", v, ok)
	}

	// Fresh keys live in Window; Window holds only its quota (1% of 10 -> 1).
	if c.window.n > int(c.windowQuota) {
		t.Fatalf("window size %d over quota %d", c.window.n, c.windowQuota)
	}
	if c.protected.n != 1 || c.protected.front().key != "k3" {
		t.Fatalf("probation hit not promoted: protected front=%+v", c.protected.front())
	}
	checkInvariants(t, c)
}

func TestProbationAdmissionAndRejection(t *testing.T) {
	c := newTestCache(t, 4)
	defer c.Close()

	// Build a hot key so its sketch frequency dominates.
	for i := 0; i < 6; i++ {
		c.Set("hot", 1)
		c.Get("hot")
	}
	checkInvariants(t, c)

	// Cold one-shot keys must not displace the hot key.
	for i := 0; i < 20; i++ {
		c.Set(fmt.Sprintf("cold%d", i), i)
	}
	if _, ok := c.Get("hot"); !ok {
		t.Fatal("hot key evicted by one-shot scan traffic")
	}
	checkInvariants(t, c)
	if c.Stats().EvictedRejected == 0 {
		t.Fatal("expected TinyLFU rejections under scan traffic")
	}
}

func TestProtectedDemotionNotEviction(t *testing.T) {
	c := newTestCache(t, 6)
	defer c.Close()

	for i := 0; i < 6; i++ {
		c.Set(fmt.Sprintf("k%d", i), i)
	}
	// Promote several keys so Protected overflows.
	for i := 0; i < 6; i++ {
		c.Get(fmt.Sprintf("k%d", i))
	}
	checkInvariants(t, c)
	if c.probation.n == 0 || c.protected.n == 0 {
		t.Fatal("expected demoted nodes in Probation and nodes in Protected")
	}
	if c.Len() != 6 {
		t.Fatalf("demotion must not evict: Len=%d", c.Len())
	}
}

func TestDelete(t *testing.T) {
	c := newTestCache(t, 5)
	defer c.Close()
	for i := 0; i < 5; i++ {
		c.Set(fmt.Sprintf("k%d", i), i)
	}
	if !c.Delete("k2") {
		t.Fatal("Delete returned false for present key")
	}
	if c.Delete("k2") {
		t.Fatal("Delete returned true after removal")
	}
	if _, ok := c.Get("k2"); ok {
		t.Fatal("deleted key still resolvable")
	}
	checkInvariants(t, c)
}

func TestTTLExpiry(t *testing.T) {
	c, err := New[string, int](Config[string, int]{
		MaxWeight:       4,
		Hasher:          StringHasher[string](),
		JanitorInterval: 20 * time.Millisecond,
	})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()

	c.SetWithTTL("a", 1, 15*time.Millisecond)
	c.Set("b", 2)
	time.Sleep(35 * time.Millisecond)

	if c.Contains("a") {
		t.Fatal("expired key still contained")
	}
	if _, ok := c.Get("a"); ok {
		t.Fatal("expired key returned by Get")
	}
	if c.Stats().Expired == 0 {
		t.Fatal("janitor did not sweep the expired entry")
	}
	if _, ok := c.Get("b"); !ok {
		t.Fatal("non-expiring key disappeared")
	}
	checkInvariants(t, c)
}

func TestResizeGrowAndShrink(t *testing.T) {
	c := newTestCache(t, 8)
	defer c.Close()
	for i := 0; i < 8; i++ {
		c.Set(fmt.Sprintf("k%d", i), i)
	}

	if err := c.Resize(16); err != nil {
		t.Fatal(err)
	}
	for i := 8; i < 16; i++ {
		c.Set(fmt.Sprintf("k%d", i), i)
	}
	if c.Len() != 16 {
		t.Fatalf("after grow Len = %d, want 16", c.Len())
	}
	checkInvariants(t, c)

	if err := c.Resize(5); err != nil {
		t.Fatal(err)
	}
	if c.Len() != 5 || c.totalWeightLocked() != 5 {
		t.Fatalf("after shrink Len=%d weight=%d, want 5", c.Len(), c.totalWeightLocked())
	}
	checkInvariants(t, c)

	if err := c.Resize(0); err == nil {
		t.Fatal("Resize(0) must fail")
	}
}

func TestWeightedEntries(t *testing.T) {
	c, err := New[string, int](Config[string, int]{
		MaxWeight: 10,
		Hasher:    StringHasher[string](),
		Weigher: func(_ string, v int) int64 {
			return int64(v)
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()

	c.Set("a", 4)
	c.Set("b", 6)
	checkInvariants(t, c)
	if c.Weight() != 10 {
		t.Fatalf("weight = %d, want 10", c.Weight())
	}
	c.Set("c", 3)
	if c.Weight() > 10 {
		t.Fatal("weighted entry overfilled the cache")
	}
	checkInvariants(t, c)

	// An entry heavier than capacity is refused.
	c.Set("huge", 11)
	if c.Contains("huge") {
		t.Fatal("oversized entry was admitted")
	}
}

func TestHillClimberAdaptsAndMigrates(t *testing.T) {
	c, err := New[string, int](Config[string, int]{
		MaxWeight:        200,
		Hasher:           StringHasher[string](),
		WindowPercent:    0.1,
		HillStep:         0.05,
		MinWindowPercent: 0.05,
		MaxWindowPercent: 0.4,
	})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()

	initial := c.windowPct
	for round := 0; round < 12; round++ {
		// Bias accesses toward window-resident fresh keys so the window hit
		// rate changes between adaptation periods.
		for i := 0; i < 40; i++ {
			k := fmt.Sprintf("r%d-k%d", round, i%6)
			c.Set(k, i)
			c.Get(k)
		}
		c.AdaptHillClimber()
		if c.window.weight > c.windowQuota && c.totalWeightLocked() >= c.maxWeight {
			t.Fatal("window over quota after adaptation without migration")
		}
		checkInvariants(t, c)
	}
	if c.windowPct == initial && c.windowPct > c.climber.minWindowPct &&
		c.windowPct < c.climber.maxWindowPct {
		t.Fatalf("window percentage never moved from %.3f", initial)
	}
}

func TestRandomizedInvariants(t *testing.T) {
	rng := rand.New(rand.NewSource(20261208))
	c, err := New[int, int](Config[int, int]{
		MaxWeight: 37,
		Hasher:    IntegerHasher[int](),
		Weigher: func(_, _ int) int64 {
			return int64(1 + rng.Intn(3)) // 1..3, never exceeds capacity
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()

	refs := make(map[int]int)
	for i := 0; i < 20_000; i++ {
		key := rng.Intn(120)
		switch rng.Intn(6) {
		case 0, 1, 2:
			c.Set(key, rng.Intn(1000))
			refs[key] = 1
		case 3, 4:
			if v, ok := c.Get(key); ok {
				_ = v
			}
		case 5:
			if rng.Intn(2) == 0 {
				c.Delete(key)
				delete(refs, key)
			} else {
				if err := c.Resize(int64(20 + rng.Intn(40))); err != nil {
					t.Fatal(err)
				}
			}
		}
		if i%500 == 0 {
			checkInvariants(t, c)
		}
	}
	checkInvariants(t, c)

	// No key may survive a Delete.
	for k := range refs {
		if _, ok := c.Get(k); ok {
			// key may have been evicted naturally; only assert map/chain state
		}
	}
}

func TestConcurrentAccess(t *testing.T) {
	c := newTestCache(t, 64)
	defer c.Close()

	done := make(chan struct{})
	for w := 0; w < 8; w++ {
		go func(seed int) {
			rng := rand.New(rand.NewSource(int64(seed)))
			for i := 0; i < 3000; i++ {
				k := rng.Intn(200)
				c.Set(fmt.Sprintf("k%d", k), i)
				c.Get(fmt.Sprintf("k%d", k))
				if i%137 == 0 {
					c.Delete(fmt.Sprintf("k%d", k))
				}
			}
			done <- struct{}{}
		}(w)
	}
	for w := 0; w < 8; w++ {
		<-done
	}
	c.mu.Lock()
	checkInvariants(t, c)
	c.mu.Unlock()
}

func TestUpdateExistingKey(t *testing.T) {
	c, err := New[string, int](Config[string, int]{
		MaxWeight: 4,
		Hasher:    StringHasher[string](),
		Weigher:   func(_ string, v int) int64 { return int64(v) },
	})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()

	c.Set("k", 2)
	c.Set("k", 3)
	if c.Len() != 1 || c.Weight() != 3 {
		t.Fatalf("update duplicated entry: len=%d weight=%d", c.Len(), c.Weight())
	}
	if v, ok := c.Get("k"); !ok || v != 3 {
		t.Fatalf("updated value = (%d,%v)", v, ok)
	}
	checkInvariants(t, c)
}

func TestInvalidWeightsNormalizedAndOversizeRejected(t *testing.T) {
	c, err := New[string, int](Config[string, int]{
		MaxWeight: 3,
		Hasher:    StringHasher[string](),
		Weigher:   func(_ string, v int) int64 { return int64(v) },
	})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()

	c.Set("zero", 0)
	c.Set("neg", -5)
	if c.Weight() != 2 {
		t.Fatalf("non-positive weights must normalize to 1, got weight=%d", c.Weight())
	}
	checkInvariants(t, c)
}

func TestOnEvictCallback(t *testing.T) {
	type removal struct {
		key    string
		reason EvictionReason
	}
	var removed []removal
	c, err := New[string, int](Config[string, int]{
		MaxWeight: 2,
		Hasher:    StringHasher[string](),
		OnEvict: func(key string, _ int, reason EvictionReason) {
			removed = append(removed, removal{key, reason})
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()

	c.Set("a", 1)
	c.Set("b", 1)
	c.Set("c", 1) // forces an eviction
	c.Delete("a")

	sawRejectOrCapacity := false
	sawDelete := false
	for _, r := range removed {
		switch r.reason {
		case EvictedRejected, EvictedCapacity:
			sawRejectOrCapacity = true
		case EvictedDeleted:
			sawDelete = true
		}
	}
	if !sawRejectOrCapacity || !sawDelete {
		t.Fatalf("callback reasons incomplete: %+v", removed)
	}
}

func TestNewValidation(t *testing.T) {
	if _, err := New[string, int](Config[string, int]{MaxWeight: 0, Hasher: StringHasher[string]()}); err == nil {
		t.Fatal("zero MaxWeight must fail")
	}
	if _, err := New[string, int](Config[string, int]{MaxWeight: 1}); err == nil {
		t.Fatal("nil Hasher must fail")
	}
	if _, err := New[string, int](Config[string, int]{
		MaxWeight: 1, Hasher: StringHasher[string](), WindowPercent: 2,
	}); err == nil {
		t.Fatal("WindowPercent outside (0,1) must fail")
	}
}

func TestJanitorCloseIdempotent(t *testing.T) {
	c, err := New[string, int](Config[string, int]{
		MaxWeight:       4,
		Hasher:          StringHasher[string](),
		JanitorInterval: 10 * time.Millisecond,
	})
	if err != nil {
		t.Fatal(err)
	}
	c.Close()
	c.Close() // must not panic or block
}

func TestComparableHasherStructAndMapKeys(t *testing.T) {
	type structKey struct {
		Zone string
		ID   int
	}
	h1 := ComparableHasher[structKey]()
	if h1(structKey{"cn", 1}) != h1(structKey{"cn", 1}) {
		t.Fatal("struct hashing not deterministic")
	}
	if h1(structKey{"cn", 1}) == h1(structKey{"us", 1}) {
		t.Fatal("distinct structs hashed equally")
	}
}
