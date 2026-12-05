package hql

import (
	"sync"
	"testing"
	"time"
)

// inProcessClient adapts a ControlPlane to the LeaseClient transport.
type inProcessClient struct {
	cp *ControlPlane
}

func (c *inProcessClient) Grant(req GrantRequest) (*Lease, float64, time.Duration, error) {
	return c.cp.Grant(req)
}

func (c *inProcessClient) Return(lease *Lease) (float64, error) {
	return c.cp.Return(lease)
}

func (c *inProcessClient) Recycle(lease *Lease) (float64, error) {
	return c.cp.Recycle(lease)
}

func newDPFixture(t *testing.T) (*FakeClock, *ControlPlane, *DataPlane) {
	t.Helper()
	clk := NewFakeClock()
	tree := newTestTree(t, clk)
	cp := NewControlPlane(ControlPlaneConfig{
		Clock:      clk,
		DefaultTTL: 500 * time.Millisecond,
		MinTTL:     10 * time.Millisecond,
		MaxTTL:     10 * time.Second,
		SkewGuard:  50 * time.Millisecond,
		MinGrant:   1,
	}, tree)
	dp := NewDataPlane(DataPlaneConfig{
		NodeID:          "routeA1a",
		Clock:           clk,
		LeaseTTL:        500 * time.Millisecond,
		CoverWindow:     100 * time.Millisecond,
		InitialRTT:      5 * time.Millisecond,
		MinBatch:        10,
		MaxBatch:        1000,
		PrefetchAhead:   20 * time.Millisecond,
		ReturnThreshold: 250 * time.Millisecond,
		ReturnFraction:  0.7,
	}, &inProcessClient{cp: cp})
	return clk, cp, dp
}

func TestDataPlaneFirstFillAndLocalConsume(t *testing.T) {
	clk, cp, dp := newDPFixture(t)

	if !dp.Allow(1) {
		t.Fatal("first Allow should synchronously fetch and succeed")
	}
	stats := dp.Stats()
	if stats.Allowed != 1 || stats.Fetched < 10 {
		t.Fatalf("unexpected stats %+v", stats)
	}
	if cp.ActiveLeases() != 1 {
		t.Fatalf("active leases %d", cp.ActiveLeases())
	}

	// Consume the rest of the batch locally without any control-plane
	// traffic beyond the initial grant.
	allowed := 1
	for dp.Allow(1) {
		allowed++
		if allowed > 1000 {
			t.Fatal("runaway grants")
		}
	}
	_ = clk
}

func TestDataPlaneExpiredLeaseRefusesAndRefetches(t *testing.T) {
	clk, _, dp := newDPFixture(t)

	if !dp.Allow(1) {
		t.Fatal("initial fill failed")
	}
	firstLease := dp.current
	firstRemaining := firstLease.Remaining()
	// Jump beyond the skew-guarded local deadline.
	clk.Advance(500 * time.Millisecond)
	// Allow retires the expired lease, synchronously refetches and then
	// succeeds; no token is ever served from the expired lease.
	if !dp.Allow(1) {
		t.Fatal("refresh after expiry should succeed")
	}
	if dp.current == firstLease {
		t.Fatal("expired lease was not replaced")
	}
	if got := firstLease.Consume(1); got != 0 {
		t.Fatalf("expired lease still consumable: %v", got)
	}
	stats := dp.Stats()
	if !approx(stats.Expired, firstRemaining, 1e-9) {
		t.Fatalf("expired accounting missing: %+v", stats)
	}
}

func TestDataPlaneAdaptiveBatchGrowsWithRate(t *testing.T) {
	clk, cp, dp := newDPFixture(t)

	// Prime the EWMA with a high consumption rate.
	dp.observe(1000)
	clk.Advance(100 * time.Millisecond)
	dp.observe(0)

	want, ttl := dp.planRequest(clk.Now())
	if want < 100 {
		t.Fatalf("adaptive batch too small at high rate: %v", want)
	}
	if ttl < dp.cfg.CoverWindow {
		t.Fatalf("ttl %v shorter than cover window %v", ttl, dp.cfg.CoverWindow)
	}

	// Cold node: batch collapses to the minimum.
	cold := NewDataPlane(DataPlaneConfig{
		NodeID:      "routeA1a",
		Clock:       clk,
		MinBatch:    10,
		MaxBatch:    1000,
		LeaseTTL:    time.Second,
		CoverWindow: 100 * time.Millisecond,
	}, &inProcessClient{cp: cp})
	want, _ = cold.planRequest(clk.Now())
	if want != 10 {
		t.Fatalf("cold start batch %v want 10", want)
	}
}

func TestDataPlaneReturnEarlyOnTrafficDrop(t *testing.T) {
	_, cp, dp := newDPFixture(t)

	if !dp.Allow(1) {
		t.Fatal("initial fill failed")
	}
	before := cp.Stats().Active
	// Lease is young and almost entirely unused: early return accepted.
	returned := dp.ReturnEarly()
	if returned <= 0 {
		t.Fatalf("early return rejected: %v", returned)
	}
	if cp.ActiveLeases() != before-1 {
		t.Fatalf("lease not returned, active %d", cp.ActiveLeases())
	}

	// Close on an empty data plane is a safe no-op return.
	if err := dp.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	if dp.Allow(1) {
		t.Fatal("closed data plane must reject")
	}
}

func TestDataPlaneCloseReturnsOutstandingLease(t *testing.T) {
	_, cp, dp := newDPFixture(t)
	if !dp.Allow(1) {
		t.Fatal("initial fill failed")
	}
	if err := dp.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	if cp.ActiveLeases() != 0 {
		t.Fatalf("outstanding lease after close: %d", cp.ActiveLeases())
	}
}

func TestDataPlaneConcurrentAllowNoPanic(t *testing.T) {
	_, _, dp := newDPFixture(t)
	var wg sync.WaitGroup
	for i := 0; i < 8; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := 0; j < 100; j++ {
				dp.Allow(1)
			}
		}()
	}
	wg.Wait()
	if err := dp.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
}
