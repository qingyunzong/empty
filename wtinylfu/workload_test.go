package wtinylfu

import (
	"fmt"
	"math/rand"
	"testing"
)

// baselineLRU is a plain weight-1 LRU used as the comparison baseline for the
// three acceptance workloads.
type baselineLRU struct {
	capacity int
	items    map[int]struct{}
	order    []int
	hits     int
	misses   int
}

func newBaselineLRU(capacity int) *baselineLRU {
	return &baselineLRU{
		capacity: capacity,
		items:    make(map[int]struct{}, capacity),
	}
}

func (l *baselineLRU) touch(key int) {
	for i, k := range l.order {
		if k == key {
			copy(l.order[1:i+1], l.order[0:i])
			l.order[0] = key
			return
		}
	}
}

func (l *baselineLRU) Get(key int) {
	if _, ok := l.items[key]; ok {
		l.hits++
		l.touch(key)
		return
	}
	l.misses++
	if len(l.items) >= l.capacity {
		victim := l.order[len(l.order)-1]
		l.order = l.order[:len(l.order)-1]
		delete(l.items, victim)
	}
	l.items[key] = struct{}{}
	l.order = append([]int{key}, l.order...)
}

func (l *baselineLRU) hitRate() float64 {
	total := l.hits + l.misses
	if total == 0 {
		return 0
	}
	return float64(l.hits) / float64(total)
}

func newWorkloadCache(t *testing.T, capacity int64) *Cache[string, int] {
	t.Helper()
	c, err := New[string, int](Config[string, int]{
		MaxWeight: capacity,
		Hasher:    StringHasher[string](),
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	return c
}

func workloadKey(i int) string { return fmt.Sprintf("obj:%d", i) }

// TestZipfHotspots streams Zipf-skewed reads: a small hot tail dominates
// traffic while a long cold tail still appears. W-TinyLFU must protect the
// hot tail far better than plain LRU.
func TestZipfHotspotWorkload(t *testing.T) {
	const (
		capacity = 200
		hot      = 1_000
		ops      = 200_000
	)
	rng := rand.New(rand.NewSource(11))
	zipf := rand.NewZipf(rng, 1.07, 1, hot-1)

	wtl := newWorkloadCache(t, capacity)
	defer wtl.Close()
	lru := newBaselineLRU(capacity)

	for i := 0; i < ops; i++ {
		key := int(zipf.Uint64())
		ks := workloadKey(key)
		if _, ok := wtl.Get(ks); !ok {
			wtl.Set(ks, key)
		}
		lru.Get(key)
	}

	wtlRate := wtl.HitRate()
	lruRate := lru.hitRate()
	t.Logf("Zipf: W-TinyLFU hit rate %.4f vs LRU %.4f", wtlRate, lruRate)
	if wtlRate <= lruRate+0.05 {
		t.Fatalf("Zipf advantage too small: wtl=%.4f lru=%.4f", wtlRate, lruRate)
	}
	if wtl.Weight() > capacity {
		t.Fatalf("capacity overrun: %d > %d", wtl.Weight(), capacity)
	}
}

// TestCyclicScanWorkload interleaves repeated scans over a keyspace much
// larger than the cache with a stable hot set. LRU is thrashed by every scan;
// TinyLFU admission keeps the hot set resident.
func TestCyclicScanWorkload(t *testing.T) {
	const (
		capacity = 250
		hot      = 50
		scanSpan = 800
		rounds   = 20
	)
	wtl := newWorkloadCache(t, capacity)
	defer wtl.Close()
	lru := newBaselineLRU(capacity)

	access := func(c *Cache[string, int], l *baselineLRU, key int) {
		ks := workloadKey(key)
		if _, ok := c.Get(ks); !ok {
			c.Set(ks, key)
		}
		l.Get(key)
	}

	// Prime the hot set.
	for r := 0; r < 5; r++ {
		for k := 0; k < hot; k++ {
			access(wtl, lru, k)
		}
	}

	for r := 0; r < rounds; r++ {
		// One full table scan of one-shot cold keys.
		for k := hot; k < hot+scanSpan; k++ {
			access(wtl, lru, k)
		}
		// Hot set is read again after the scan.
		for k := 0; k < hot; k++ {
			access(wtl, lru, k)
		}
	}

	wtlRate := wtl.HitRate()
	lruRate := lru.hitRate()
	t.Logf("Scan: W-TinyLFU hit rate %.4f vs LRU %.4f", wtlRate, lruRate)
	if wtlRate <= lruRate+0.1 {
		t.Fatalf("scan resistance too weak: wtl=%.4f lru=%.4f", wtlRate, lruRate)
	}

	retained := 0
	for k := 0; k < hot; k++ {
		if wtl.Contains(workloadKey(k)) {
			retained++
		}
	}
	t.Logf("hot-set retention after scans: %d/%d", retained, hot)
	if retained < hot/2 {
		t.Fatalf("scan evicted most of the hot set: retained=%d/%d", retained, hot)
	}
	if wtl.Weight() > capacity {
		t.Fatalf("capacity overrun: %d > %d", wtl.Weight(), capacity)
	}
}

// TestBurstHotspotDrift shifts the active hot region abruptly several times.
// Sketch aging must let new hotspots overtake stale ones while LRU wastes its
// capacity warming up after every drift.
func TestBurstDriftWorkload(t *testing.T) {
	const (
		capacity  = 150
		hotSize   = 60
		regions   = 6
		regionGap = 1_000
		bursts    = 40
		noiseSize = 3_000
		noiseLen  = 200
	)
	// A shorter sampling period lets aged-out hotspots fade promptly when the
	// active region drifts, which is the scenario W-TinyLFU targets.
	wtl, err := New[string, int](Config[string, int]{
		MaxWeight:  capacity,
		Hasher:     StringHasher[string](),
		SampleSize: 2 * capacity,
	})
	if err != nil {
		t.Fatal(err)
	}
	defer wtl.Close()
	lru := newBaselineLRU(capacity)
	rng := rand.New(rand.NewSource(29))

	access := func(key int) {
		ks := workloadKey(key)
		if _, ok := wtl.Get(ks); !ok {
			wtl.Set(ks, key)
		}
		lru.Get(key)
	}

	for b := 0; b < bursts; b++ {
		base := (b % regions) * regionGap
		// Stationary burst on the current hot region.
		for rep := 0; rep < 10; rep++ {
			for j := 0; j < hotSize*4; j++ {
				access(base + rng.Intn(hotSize))
			}
			// Sparse one-shot background traffic pollutes pure LRU but is
			// filtered by TinyLFU admission.
			for j := 0; j < noiseLen; j++ {
				access(20_000 + rng.Intn(noiseSize))
			}
		}
	}

	wtlRate := wtl.HitRate()
	lruRate := lru.hitRate()
	t.Logf("Drift: W-TinyLFU hit rate %.4f vs LRU %.4f", wtlRate, lruRate)
	if wtlRate <= lruRate+0.05 {
		t.Fatalf("drift adaptation no better than LRU: wtl=%.4f lru=%.4f", wtlRate, lruRate)
	}
	if wtl.Weight() > capacity {
		t.Fatalf("capacity overrun: %d > %d", wtl.Weight(), capacity)
	}
}

// TestNoCountLeakage verifies that aging keeps counters bounded and that
// repeated capacity churn never leaves dangling entries or counters.
func TestNoCountLeakage(t *testing.T) {
	c := newWorkloadCache(t, 50)
	defer c.Close()

	for cycle := 0; cycle < 50; cycle++ {
		for i := 0; i < 500; i++ {
			k := workloadKey(i)
			c.Set(k, i)
			c.Get(k)
		}
		if err := c.Resize(int64(20 + cycle%60)); err != nil {
			t.Fatal(err)
		}
		for i := 0; i < 250; i++ {
			c.Delete(workloadKey(i))
		}
	}

	for r := 0; r < sketchRows; r++ {
		for _, word := range c.sketch.rows[r] {
			if word&0xeeeeeeeeeeeeeeee != 0 {
				t.Fatalf("counter nibble out of 4-bit range in row %d: %x", r, word)
			}
		}
	}
	if c.Len() != c.window.n+c.probation.n+c.protected.n {
		t.Fatal("map/list length divergence after churn")
	}
	if c.Weight() > c.maxWeight {
		t.Fatalf("capacity overrun: %d > %d", c.Weight(), c.maxWeight)
	}
}
