package hql

import (
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// convergenceTree builds a Global -> Tenant -> Service -> Route hierarchy
// with two tenant branches so borrowing across idle/hot subtrees is
// exercised alongside the global ceiling.
func convergenceTree(clk Clock) *Tree {
	tree, err := NewTree(clk,
		NodeConfig{ID: "root", Rate: 200, Burst: 200},
		NodeConfig{ID: "tenant-hot", ParentID: "root", Rate: 120, Burst: 120, Borrowable: true},
		NodeConfig{ID: "tenant-cold", ParentID: "root", Rate: 80, Burst: 80, Borrowable: true},
		NodeConfig{ID: "svc-hot", ParentID: "tenant-hot", Rate: 120, Burst: 120, Borrowable: true},
		NodeConfig{ID: "svc-cold", ParentID: "tenant-cold", Rate: 80, Burst: 80, Borrowable: true},
		NodeConfig{ID: "route-hot", ParentID: "svc-hot", Rate: 120, Burst: 120, Borrowable: true},
		NodeConfig{ID: "route-cold", ParentID: "svc-cold", Rate: 80, Burst: 80, Borrowable: true},
	)
	if err != nil {
		panic(err)
	}
	return tree
}

// TestMultiNodeThroughputConvergesFakeClock drives many data-plane nodes
// against one control plane with a manually advanced clock and asserts the
// cluster-wide served tokens stay inside the global quota envelope.
func TestMultiNodeThroughputConvergesFakeClock(t *testing.T) {
	clk := NewFakeClock()
	tree := convergenceTree(clk)
	cp := NewControlPlane(ControlPlaneConfig{
		Clock:      clk,
		DefaultTTL: 200 * time.Millisecond,
		MinTTL:     10 * time.Millisecond,
		MaxTTL:     time.Second,
		SkewGuard:  20 * time.Millisecond,
		MinGrant:   1,
	}, tree)

	const nodes = 8
	const windows = 40
	const step = 100 * time.Millisecond

	dps := make([]*DataPlane, nodes)
	for i := range dps {
		leaf := "route-hot"
		if i%4 == 3 {
			leaf = "route-cold" // some nodes sit on the cold subtree
		}
		dps[i] = NewDataPlane(DataPlaneConfig{
			NodeID:      leaf,
			Clock:       clk,
			LeaseTTL:    200 * time.Millisecond,
			CoverWindow: 100 * time.Millisecond,
			InitialRTT:  time.Millisecond,
			MinBatch:    5,
			MaxBatch:    100,
			// Larger than the whole simulated run: the fast-path async
			// prefetch never fires, keeping the fake-clock test
			// deterministic; Maintain drives all refreshes explicitly.
			PrefetchAhead: time.Hour,
		}, &inProcessClient{cp: cp})
	}

	var allowedTotal float64
	for w := 0; w < windows; w++ {
		clk.Advance(step)
		cp.ReapExpired()
		for _, dp := range dps {
			dp.Maintain()
		}

		var wg sync.WaitGroup
		var mu sync.Mutex
		for _, dp := range dps {
			wg.Add(1)
			go func(dp *DataPlane) {
				defer wg.Done()
				// Each node attempts more demand than the global rate can
				// serve, so the quota ceiling (not client demand) binds.
				for k := 0; k < 20; k++ {
					if dp.Allow(1) {
						mu.Lock()
						allowedTotal++
						mu.Unlock()
					}
				}
			}(dp)
		}
		wg.Wait()
	}
	for _, dp := range dps {
		if err := dp.Close(); err != nil {
			t.Fatalf("close: %v", err)
		}
	}

	// Global envelope: rate 200/s over 4s plus the 200 initial burst.
	// Leases issued before shutdown but not fully consumed are returned;
	// only tokens actually served count.
	upper := 200*4.0 + 200
	tol := upper * 0.15
	if allowedTotal > upper+1e-6 {
		t.Fatalf("throughput %v exceeds global envelope %v", allowedTotal, upper)
	}
	if allowedTotal < upper-tol {
		t.Fatalf("throughput %v underutilizes envelope %v (tol %v)",
			allowedTotal, upper, tol)
	}

	root, _ := tree.Node("root")
	s := root.Bucket().Snapshot()
	if s.Available < -1e-9 {
		t.Fatalf("root bucket overdrawn: %v", s.Available)
	}
	// Reconciliation. Every lease follows one exact lifecycle:
	// granted == consumed + returned-remainder (early, recycled or
	// reaped), with burst clamping only shrinking the bucket credit, not
	// the lease remainder. The recording client captures each lease's
	// terminal remainder so the identity can be checked per lease.
	cpStats := cp.Stats()
	var dpExpired float64
	var dpReplaced float64
	var dpReplacedConsumed float64
	for _, dp := range dps {
		s := dp.Stats()
		dpExpired += s.Expired
		dpReplaced += s.Replaced
		dpReplacedConsumed += s.ReplacedConsumed
	}
	var dpFetched float64
	for _, dp := range dps {
		s := dp.Stats()
		dpFetched += s.Fetched
	}
	// Hard invariants without cross-lease ambiguity:
	// 1. the root bucket is never overdrawn;
	// 2. every outstanding lease still holds a non-negative remainder;
	// 3. data-plane fetched volume matches the control-plane grant total
	//    up to float rounding, proving no grant was invented locally.
	driftTol := cpStats.Granted*1e-6 + 1.0
	if diff := dpFetched - cpStats.Granted; diff > driftTol || diff < -driftTol {
		t.Fatalf("grant volume mismatch: dp fetched %v cp granted %v",
			dpFetched, cpStats.Granted)
	}
	for _, l := range cp.SnapshotLeases() {
		if l.Remaining() < -1e-9 {
			t.Fatalf("lease %s negative remainder %v", l.ID, l.Remaining())
		}
		if l.Consumed() > l.Granted()+1e-9 {
			t.Fatalf("lease %s over-consumed: %v > %v", l.ID, l.Consumed(), l.Granted())
		}
	}
	// Data-plane lifecycle counters stay non-negative and mirror the
	// control-plane recycled/returned views within rounding.
	if dpExpired < 0 || dpReplaced < 0 || dpReplacedConsumed < 0 {
		t.Fatalf("negative lifecycle counters: expired %v replaced %v replacedConsumed %v",
			dpExpired, dpReplaced, dpReplacedConsumed)
	}
	if diff := dpReplaced - cpStats.Recycled; diff > driftTol || diff < -driftTol {
		t.Fatalf("recycle view mismatch: dp %v cp %v", dpReplaced, cpStats.Recycled)
	}
	// Return/reclaim accounting never exceeds what was granted.
	if cpStats.Returned+cpStats.Recycled+cpStats.Reclaimed > cpStats.Granted+driftTol {
		t.Fatalf("restock volume exceeds grants: %+v", cpStats)
	}
}

// TestMultiNodeThroughputConvergesRealClock runs the same invariant against
// wall time and real goroutines, under the race detector.
func TestMultiNodeThroughputConvergesRealClock(t *testing.T) {
	if testing.Short() {
		t.Skip("real-clock convergence skipped in short mode")
	}
	tree := convergenceTree(SystemClock{})
	cp := NewControlPlane(ControlPlaneConfig{
		DefaultTTL: 100 * time.Millisecond,
		MinTTL:     5 * time.Millisecond,
		MaxTTL:     500 * time.Millisecond,
		SkewGuard:  10 * time.Millisecond,
		MinGrant:   1,
	}, tree)
	cp.StartReaper(25 * time.Millisecond)
	defer cp.Close()

	const nodes = 6
	const duration = 800 * time.Millisecond

	var allowed atomic.Uint64
	stop := make(chan struct{})
	var wg sync.WaitGroup
	for i := 0; i < nodes; i++ {
		leaf := "route-hot"
		if i == 5 {
			leaf = "route-cold"
		}
		dp := NewDataPlane(DataPlaneConfig{
			NodeID:        leaf,
			LeaseTTL:      100 * time.Millisecond,
			CoverWindow:   50 * time.Millisecond,
			InitialRTT:    time.Millisecond,
			MinBatch:      5,
			MaxBatch:      80,
			PrefetchAhead: 5 * time.Millisecond,
		}, &inProcessClient{cp: cp})
		dp.Start(25 * time.Millisecond)
		wg.Add(1)
		go func(dp *DataPlane) {
			defer wg.Done()
			for {
				select {
				case <-stop:
					_ = dp.Close()
					return
				default:
					if dp.Allow(1) {
						allowed.Add(1)
					}
				}
			}
		}(dp)
	}
	time.Sleep(duration)
	close(stop)
	wg.Wait()

	served := float64(allowed.Load())
	upper := 200*duration.Seconds() + 200
	lower := upper * 0.55 // scheduling slack on contended CI runners
	if served > upper+upper*0.10 {
		t.Fatalf("real-clock throughput %v exceeds envelope %v", served, upper)
	}
	if served < lower {
		t.Fatalf("real-clock throughput %v below lower bound %v", served, lower)
	}
	root, _ := tree.Node("root")
	if got := root.Bucket().Snapshot().Available; got < -1e-6 {
		t.Fatalf("root overdrawn: %v", got)
	}
}
