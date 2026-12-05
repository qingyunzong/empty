package hql

import (
	"errors"
	"sync"
	"testing"
	"time"
)

func newCPFixture(t *testing.T) (*FakeClock, *ControlPlane, *Tree) {
	t.Helper()
	clk := NewFakeClock()
	tree := newTestTree(t, clk)
	cp := NewControlPlane(ControlPlaneConfig{
		Clock:      clk,
		DefaultTTL: time.Second,
		MinTTL:     10 * time.Millisecond,
		MaxTTL:     10 * time.Second,
		SkewGuard:  100 * time.Millisecond,
		MinGrant:   1,
	}, tree)
	return clk, cp, tree
}

func TestGrantIssuesLeaseAndChargesPath(t *testing.T) {
	clk, cp, tree := newCPFixture(t)

	lease, granted, wait, err := cp.Grant(GrantRequest{NodeID: "routeA1a", Want: 30, TTL: time.Second})
	if err != nil || wait != 0 {
		t.Fatalf("grant: err %v wait %v", err, wait)
	}
	if !approx(granted, 30, 1e-9) || lease.Granted() != 30 {
		t.Fatalf("granted %v lease %v", granted, lease.Granted())
	}
	// Local deadline is shortened by the skew guard.
	wantLocal := clk.Now().Add(time.Second - 100*time.Millisecond)
	if !lease.LocalExpireAt.Equal(wantLocal) {
		t.Fatalf("local expire %v want %v", lease.LocalExpireAt, wantLocal)
	}
	if !lease.ExpireAt.Equal(clk.Now().Add(time.Second)) {
		t.Fatalf("control expire %v", lease.ExpireAt)
	}
	if cp.ActiveLeases() != 1 {
		t.Fatalf("active leases %d", cp.ActiveLeases())
	}
	root, _ := tree.Node("root")
	if got := root.Bucket().Available(); !approx(got, 70, 1e-9) {
		t.Fatalf("root available %v want 70", got)
	}
}

func TestGrantPartialAndRetry(t *testing.T) {
	_, cp, _ := newCPFixture(t)
	// Root burst is 100; ask for far more and expect a partial grant up
	// to the weakest node on the path.
	lease, granted, _, err := cp.Grant(GrantRequest{NodeID: "routeA1a", Want: 500, TTL: time.Second})
	if err != nil {
		t.Fatalf("partial grant: %v", err)
	}
	if granted < 1 || granted > 100 {
		t.Fatalf("partial grant out of bounds: %v", granted)
	}
	if lease.Remaining() != granted {
		t.Fatalf("lease remaining %v granted %v", lease.Remaining(), granted)
	}
}

func TestGrantDeniesWhenFullyExhausted(t *testing.T) {
	clk, cp, tree := newCPFixture(t)
	root, _ := tree.Node("root")
	root.Bucket().Take(100)

	_, _, wait, err := cp.Grant(GrantRequest{NodeID: "routeA1a", Want: 5, TTL: time.Second})
	if !errors.Is(err, ErrTryAgain) {
		t.Fatalf("want ErrTryAgain, got %v", err)
	}
	if wait <= 0 {
		t.Fatalf("expected positive retry wait, got %v", wait)
	}

	// After refill at root rate 100/s, grants work again.
	clk.Advance(100 * time.Millisecond)
	lease, granted, _, err := cp.Grant(GrantRequest{NodeID: "routeA1a", Want: 5, TTL: time.Second})
	if err != nil || granted != 5 {
		t.Fatalf("post-refill grant: err %v granted %v", err, granted)
	}
	if lease == nil {
		t.Fatal("lease nil")
	}
}

func TestLeaseExpiryPreventsCrossWindowBurst(t *testing.T) {
	clk, cp, tree := newCPFixture(t)
	root, _ := tree.Node("root")

	lease, _, _, err := cp.Grant(GrantRequest{NodeID: "routeA1a", Want: 40, TTL: time.Second})
	if err != nil {
		t.Fatal(err)
	}
	// Consume only 10 locally; 30 remain outstanding.
	if got := lease.Consume(10); got != 10 {
		t.Fatalf("consume %v", got)
	}

	// Before the local (skew-guarded) deadline, the lease is still valid.
	clk.Advance(800 * time.Millisecond)
	if lease.ExpiredAt(clk.Now()) {
		t.Fatal("lease expired before local deadline")
	}
	// At local deadline, data plane must stop serving even though the
	// control-plane deadline has not arrived: skew protection.
	clk.Advance(100 * time.Millisecond)
	if !lease.ExpiredAt(clk.Now()) {
		t.Fatal("lease should be locally expired at skew-guarded deadline")
	}
	// Defense in depth: even a direct Consume after the local deadline is
	// refused, so remaining tokens can never cause cross-window bursts.
	if got := lease.Consume(10); got != 0 {
		t.Fatalf("expired lease served tokens: %v", got)
	}
	if lease.Remaining() != 30 {
		t.Fatalf("expired lease remainder changed: %v", lease.Remaining())
	}

	// Reaper must not reclaim before the true control-plane deadline.
	if reaped := cp.ReapExpired(); reaped != 0 {
		t.Fatalf("early reaping: %v", reaped)
	}
	clk.Advance(100 * time.Millisecond)
	reaped := cp.ReapExpired()
	if !approx(reaped, 30, 1e-9) {
		t.Fatalf("reaped %v want 30", reaped)
	}
	// Reclaimed tokens return to the issuing buckets. Here the root has
	// refilled to its burst over the elapsed second, so the return is
	// clamped at Burst: the hard cap can never be inflated.
	if got := root.Bucket().Available(); got > root.Bucket().Snapshot().Burst+1e-9 {
		t.Fatalf("reclaim inflated root beyond burst: %v", got)
	}
	stats := cp.Stats()
	if !approx(stats.Reclaimed, 30, 1e-9) {
		t.Fatalf("reclaimed accounting %v want 30", stats.Reclaimed)
	}
	if cp.ActiveLeases() != 0 {
		t.Fatalf("lease still tracked: %d", cp.ActiveLeases())
	}
	// Reaping twice is a no-op.
	if got := cp.ReapExpired(); got != 0 {
		t.Fatalf("double reaping: %v", got)
	}
}

func TestEarlyReturnRestoresTokens(t *testing.T) {
	_, cp, tree := newCPFixture(t)
	root, _ := tree.Node("root")

	lease, _, _, err := cp.Grant(GrantRequest{NodeID: "routeA1a", Want: 40, TTL: time.Second})
	if err != nil {
		t.Fatal(err)
	}
	lease.Consume(8)
	before := root.Bucket().Available()
	returned, err := cp.Return(lease)
	if err != nil || !approx(returned, 32, 1e-9) {
		t.Fatalf("return: n %v err %v", returned, err)
	}
	// The root had room for all 32; other lenders may be clamped at burst.
	if got := root.Bucket().Available(); !approx(got, before+32, 1e-9) {
		t.Fatalf("root after return %v want %v", got, before+32)
	}
	if _, err := cp.Return(lease); !errors.Is(err, ErrLeaseClosed) {
		t.Fatalf("double return want ErrLeaseClosed, got %v", err)
	}
}

func TestPartialReturnNeverNegativeAndClampIsAccounted(t *testing.T) {
	clk, cp, tree := newCPFixture(t)
	// Grant 40 along the full path: leaf 5, svc 10, tenant 20, root 40.
	lease, _, _, err := cp.Grant(GrantRequest{NodeID: "routeA1a", Want: 40, TTL: time.Second})
	if err != nil {
		t.Fatal(err)
	}
	lease.Consume(8)

	// Internal scaling must never emit a negative per-node credit.
	scaled := cp.scaleResult(lease, 32)
	var sum float64
	for id, part := range scaled.Charged {
		if part < 0 {
			t.Fatalf("negative return credit at %s: %v", id, part)
		}
		sum += part
	}
	if !approx(sum, 32, 1e-9) {
		t.Fatalf("scaled return sums %v want 32", sum)
	}

	// Refill the soft buckets to their burst (root stays partially
	// drained). Returning the lease must clamp at burst and record the
	// rejected amount instead of inflating any bucket.
	clk.Advance(time.Second)
	for _, id := range []string{"routeA1a", "svcA1", "tenantA"} {
		n, _ := tree.Node(id)
		if got := n.Bucket().Available(); got > n.Bucket().Snapshot().Burst+1e-9 {
			t.Fatalf("node %s above burst before return", id)
		}
	}
	returned, err := cp.Return(lease)
	if err != nil || !approx(returned, 32, 1e-9) {
		t.Fatalf("return: n %v err %v", returned, err)
	}
	for _, id := range []string{"routeA1a", "svcA1", "tenantA", "root"} {
		n, _ := tree.Node(id)
		s := n.Bucket().Snapshot()
		if s.Available > s.Burst+1e-9 {
			t.Fatalf("node %s inflated beyond burst: %v > %v", id, s.Available, s.Burst)
		}
	}
	if cp.Stats().Clamped < 0 {
		t.Fatal("negative clamped accounting")
	}
}

func TestConcurrentGrantsRespectGlobalHardCap(t *testing.T) {
	clk, cp, _ := newCPFixture(t)
	var wg sync.WaitGroup
	var totalGranted float64
	var mu sync.Mutex

	for i := 0; i < 16; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := 0; j < 50; j++ {
				lease, granted, _, err := cp.Grant(GrantRequest{
					NodeID: "routeA1a",
					Want:   3,
					TTL:    time.Second,
				})
				if err != nil {
					continue
				}
				mu.Lock()
				totalGranted += granted
				mu.Unlock()
				_ = lease
			}
		}()
	}
	wg.Wait()

	// Frozen clock: only the initial 100 root burst can ever be granted.
	if totalGranted > 100+1e-6 {
		t.Fatalf("global hard cap breached: granted %v", totalGranted)
	}
	stats := cp.Stats()
	if stats.Granted > 100+1e-6 {
		t.Fatalf("stats granted %v", stats.Granted)
	}
	if stats.Grants == 0 {
		t.Fatal("no grants recorded")
	}
	_ = clk
}
