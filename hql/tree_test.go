package hql

import (
	"sync"
	"testing"
	"time"
)

// newTestTree builds:
//
//	root(rate 100, burst 100, hard)
//	└─ tenantA(rate 20, burst 20, borrowable)
//	   ├─ svcA1(rate 10, burst 10, borrowable)
//	   │  └─ routeA1a(rate 5, burst 5, borrowable)
//	   └─ svcA2(rate 10, burst 10, borrowable)
//	      └─ routeA2a(rate 5, burst 5, borrowable)
func newTestTree(t *testing.T, clk Clock) *Tree {
	t.Helper()
	tree, err := NewTree(clk,
		NodeConfig{ID: "root", Rate: 100, Burst: 100},
		NodeConfig{ID: "tenantA", ParentID: "root", Rate: 20, Burst: 20, Borrowable: true},
		NodeConfig{ID: "svcA1", ParentID: "tenantA", Rate: 10, Burst: 10, Borrowable: true},
		NodeConfig{ID: "svcA2", ParentID: "tenantA", Rate: 10, Burst: 10, Borrowable: true},
		NodeConfig{ID: "routeA1a", ParentID: "svcA1", Rate: 5, Burst: 5, Borrowable: true},
		NodeConfig{ID: "routeA2a", ParentID: "svcA2", Rate: 5, Burst: 5, Borrowable: true},
	)
	if err != nil {
		t.Fatalf("NewTree: %v", err)
	}
	return tree
}

func TestHierarchicalTakeChargesEveryLevel(t *testing.T) {
	clk := NewFakeClock()
	tree := newTestTree(t, clk)

	res, wait, err := tree.Take("routeA1a", 5)
	if err != nil || wait != 0 || res.Granted != 5 {
		t.Fatalf("take: granted %v wait %v err %v", res.Granted, wait, err)
	}
	// The leaf spends its own 5; the root independently accounts the
	// same 5 against the global hard cap.
	wantAvail := map[string]float64{"routeA1a": 0, "svcA1": 10, "tenantA": 20, "root": 95}
	for id, want := range wantAvail {
		node, _ := tree.Node(id)
		if got := node.Bucket().Available(); !approx(got, want, 1e-9) {
			t.Fatalf("node %s available %v want %v", id, got, want)
		}
	}
	// The same 5 tokens are reserved at the leaf and charged at the root,
	// so per-node charges sum to 10 while only 5 requests were granted.
	if got := res.TotalCharged(); !approx(got, 10, 1e-9) {
		t.Fatalf("total charged %v want 10", got)
	}
	if got := res.Granted; !approx(got, 5, 1e-9) {
		t.Fatalf("granted %v want 5", got)
	}
}

func TestHierarchicalHardRejectRollsBackAtomically(t *testing.T) {
	clk := NewFakeClock()
	tree := newTestTree(t, clk)

	// Drain the root directly. Lower buckets keep their local quota, so
	// the leaf and ancestors can be pre-deducted before the root rejects.
	root, _ := tree.Node("root")
	root.Bucket().Take(100)

	route, _ := tree.Node("routeA1a")
	svc, _ := tree.Node("svcA1")
	tenant, _ := tree.Node("tenantA")
	beforeRoute := route.Bucket().Available()
	beforeSvc := svc.Bucket().Available()
	beforeTenant := tenant.Bucket().Available()

	res, wait, err := tree.Take("routeA1a", 5)
	if err != nil {
		t.Fatalf("unexpected err %v", err)
	}
	if res.Granted != 0 || wait <= 0 {
		t.Fatalf("expected rejection with wait, granted %v wait %v", res.Granted, wait)
	}

	// No token may leak: every level restores its pre-call availability.
	if got := route.Bucket().Available(); !approx(got, beforeRoute, 1e-9) {
		t.Fatalf("route leaked: %v vs %v", got, beforeRoute)
	}
	if got := svc.Bucket().Available(); !approx(got, beforeSvc, 1e-9) {
		t.Fatalf("svc leaked: %v vs %v", got, beforeSvc)
	}
	if got := tenant.Bucket().Available(); !approx(got, beforeTenant, 1e-9) {
		t.Fatalf("tenant leaked: %v vs %v", got, beforeTenant)
	}
	if got := root.Bucket().Available(); !approx(got, 0, 1e-9) {
		t.Fatalf("root mutated on failure: %v", got)
	}
	if tenant.BorrowedOut() != 0 || svc.BorrowedOut() != 0 {
		t.Fatalf("borrow markers leaked: tenant %v svc %v", tenant.BorrowedOut(), svc.BorrowedOut())
	}
}

func TestBorrowPreemptsIdleSiblingWithoutBreakingAncestorCaps(t *testing.T) {
	clk := NewFakeClock()
	tree := newTestTree(t, clk)

	// routeA1a owns 5 local. Ask 18: route 5, svc 10, tenant 20 -> 27
	// route pays 5, svc lends 10, tenant lends 3, root pays all 18 as
	// the global hard node.
	res, wait, err := tree.Take("routeA1a", 18)
	if err != nil || wait != 0 || res.Granted != 18 {
		t.Fatalf("borrow take: granted %v wait %v err %v", res.Granted, wait, err)
	}
	// Tokens came from the leaf, the lending ancestors and the root.
	route, _ := tree.Node("routeA1a")
	svc, _ := tree.Node("svcA1")
	tenant, _ := tree.Node("tenantA")
	if got := route.Bucket().Available(); got != 0 {
		t.Fatalf("route should be empty, got %v", got)
	}
	if got := svc.Bucket().Available(); got != 0 {
		t.Fatalf("svc should be empty after lending, got %v", got)
	}
	if got := tenant.Bucket().Available(); !approx(got, 17, 1e-9) {
		t.Fatalf("tenant lent 3, want avail 17 got %v", got)
	}
	if got := tenant.BorrowedOut(); !approx(got, 3, 1e-9) {
		t.Fatalf("tenant borrow marker %v want 3", got)
	}
	if got := svc.BorrowedOut(); !approx(got, 10, 1e-9) {
		t.Fatalf("svc borrow marker %v want 10", got)
	}
	root, _ := tree.Node("root")
	if got := root.Bucket().Available(); !approx(got, 82, 1e-9) {
		t.Fatalf("root available %v want 82", got)
	}

	// The idle sibling route still holds its full local quota; its own
	// requests now compete for the same tenant/root capacity.
	sibling, _ := tree.Node("routeA2a")
	if got := sibling.Bucket().Available(); got != 5 {
		t.Fatalf("sibling local bucket touched: %v", got)
	}

	// Exhaust the root again and confirm even a borrowable subtree
	// cannot exceed the global hard cap.
	root.Bucket().Take(root.Bucket().Available())
	res, wait, _ = tree.Take("routeA2a", 1)
	if res.Granted != 0 || wait <= 0 {
		t.Fatalf("root cap breached: granted %v wait %v", res.Granted, wait)
	}

	// Put restores every charged bucket and unwinds borrow markers.
	tree.Put(TakeResult{
		LeafID: "routeA1a",
		Charged: map[string]float64{
			"routeA1a": 5, "svcA1": 10, "tenantA": 3, "root": 18,
		},
		Borrowed: map[string]bool{"tenantA": true, "svcA1": true},
	})
	if got := tenant.BorrowedOut(); got != 0 {
		t.Fatalf("borrow marker after put: %v", got)
	}
	if got := svc.BorrowedOut(); got != 0 {
		t.Fatalf("svc borrow marker after put: %v", got)
	}
	if got := route.Bucket().Available(); !approx(got, 5, 1e-9) {
		t.Fatalf("route restored: %v", got)
	}
}

func TestHardMiddleNodeStillCapsItsSubtree(t *testing.T) {
	clk := NewFakeClock()
	tree, err := NewTree(clk,
		NodeConfig{ID: "root", Rate: 1000, Burst: 1000},
		NodeConfig{ID: "hardTenant", ParentID: "root", Rate: 10, Burst: 10, Borrowable: false},
		NodeConfig{ID: "route", ParentID: "hardTenant", Rate: 100, Burst: 100, Borrowable: true},
	)
	if err != nil {
		t.Fatal(err)
	}
	res, wait, _ := tree.Take("route", 50)
	if res.Granted != 0 || wait <= 0 {
		t.Fatalf("hard tenant must cap subtree: granted %v wait %v", res.Granted, wait)
	}
	hard, _ := tree.Node("hardTenant")
	if got := hard.Bucket().Available(); got != 10 {
		t.Fatalf("hard tenant leaked tokens: %v", got)
	}
}

func TestConcurrentTakesNeverOverdraw(t *testing.T) {
	clk := NewFakeClock()
	tree := newTestTree(t, clk)
	root, _ := tree.Node("root")

	var wg sync.WaitGroup
	for i := 0; i < 8; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := 0; j < 200; j++ {
				res, _, err := tree.Take("routeA1a", 1)
				if err != nil {
					t.Errorf("take: %v", err)
					return
				}
				if res.Granted == 1 {
					time.Sleep(time.Microsecond)
				}
			}
		}()
	}
	wg.Wait()

	// Initial root burst is 100; no refill happened (fake clock frozen),
	// so total granted can never exceed 100 and the bucket never goes
	// negative.
	s := root.Bucket().Snapshot()
	if s.Available < 0 {
		t.Fatalf("root overdrawn: %v", s.Available)
	}
	if s.Granted > 100+1e-9 {
		t.Fatalf("granted beyond hard cap: %v", s.Granted)
	}
	if !approx(s.Available, 100-s.Granted, 1e-9) {
		t.Fatalf("accounting drift: avail %v granted %v", s.Available, s.Granted)
	}
}
