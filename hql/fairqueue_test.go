package hql

import "testing"

func TestFairSchedulerSmallRequestsNotStarved(t *testing.T) {
	clk := NewFakeClock()
	tree, err := NewTree(clk,
		NodeConfig{ID: "root", Rate: 10, Burst: 100},
		NodeConfig{ID: "big", ParentID: "root", Rate: 10, Burst: 100, Borrowable: true},
		NodeConfig{ID: "small", ParentID: "root", Rate: 10, Burst: 100, Borrowable: true},
	)
	if err != nil {
		t.Fatal(err)
	}
	cp := NewControlPlane(ControlPlaneConfig{Clock: clk, MinGrant: 1}, tree)
	fs := NewFairScheduler(clk, cp)

	// A huge request reserves a far-future slot.
	if !fs.Submit(Request{ID: "huge", TenantID: "t-big", LeafID: "big", Cost: 500}) {
		t.Fatal("huge request should be accepted with a reservation")
	}
	// Small requests keep earlier virtual time and become ready first as
	// the bucket refills.
	for i := 0; i < 20; i++ {
		if !fs.Submit(Request{ID: "small", TenantID: "t-small", LeafID: "small", Cost: 1}) {
			t.Fatalf("small request %d rejected", i)
		}
	}
	if fs.Pending() != 21 {
		t.Fatalf("pending %d want 21", fs.Pending())
	}

	var served []string
	fs.Process(func(r Request) { served = append(served, r.ID) })
	// Initial root burst (100) covers small requests immediately; the
	// 500-token request cannot be ready yet.
	if len(served) != 20 {
		t.Fatalf("served %d requests, want the 20 small ones first", len(served))
	}
	for _, id := range served {
		if id != "small" {
			t.Fatalf("large request jumped the queue: %s", id)
		}
	}

	// Advance enough for the big reservation to mature; it then drains.
	clk.Advance(50 * 1e9) // root refills 10/s -> 500 tokens in 50s minus burst
	fs.Process(func(r Request) { served = append(served, r.ID) })
	if fs.Pending() != 0 {
		t.Fatalf("queue should have drained, pending %d", fs.Pending())
	}
	stats := fs.Stats()
	if stats.Served != 21 || stats.Dropped != 0 {
		t.Fatalf("stats %+v", stats)
	}
}

func TestFairSchedulerDeadlineDegradation(t *testing.T) {
	clk := NewFakeClock()
	tree, err := NewTree(clk,
		NodeConfig{ID: "root", Rate: 1, Burst: 1},
		NodeConfig{ID: "leaf", ParentID: "root", Rate: 1, Burst: 1, Borrowable: true},
	)
	if err != nil {
		t.Fatal(err)
	}
	cp := NewControlPlane(ControlPlaneConfig{Clock: clk, MinGrant: 1}, tree)
	fs := NewFairScheduler(clk, cp)

	// One token available now; a second cost-10 request needs ~10s.
	if !fs.Submit(Request{ID: "ok", TenantID: "t", LeafID: "leaf", Cost: 1}) {
		t.Fatal("first request should fit")
	}
	ok := fs.Submit(Request{
		ID:       "too-slow",
		TenantID: "t",
		LeafID:   "leaf",
		Cost:     10,
		Deadline: 1_000_000_000, // 1s max queueing
	})
	if ok {
		t.Fatal("request beyond deadline must be degraded, not enqueued")
	}
	if stats := fs.Stats(); stats.Dropped != 1 {
		t.Fatalf("drop stats %+v", stats)
	}
}
