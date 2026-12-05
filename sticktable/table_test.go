package sticktable

import (
	"net/netip"
	"testing"
	"time"
)

func newTestTable(t *testing.T, capacity int, ttl time.Duration) (*Table, *MockClock) {
	t.Helper()
	clock := NewMockClock(time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC))
	tbl, err := New(Config{
		NodeID:      "node-a",
		Capacity:    capacity,
		RatePeriods: []time.Duration{time.Second, 10 * time.Second},
		DefaultTTL:  ttl,
		Clock:       clock,
	})
	if err != nil {
		t.Fatalf("New: %v", err)
	}
	return tbl, clock
}

func TestKeyKinds(t *testing.T) {
	v4, err := ParseKey("192.0.2.10")
	if err != nil || v4.Kind() != KindIPv4 {
		t.Fatalf("ipv4 parse: %+v err=%v", v4, err)
	}
	v6, err := ParseKey("2001:db8::1")
	if err != nil || v6.Kind() != KindIPv6 {
		t.Fatalf("ipv6 parse: %+v err=%v", v6, err)
	}
	addr := netip.MustParseAddr("2001:db8::1")
	if got := IPKey(addr); got.String() != v6.String() || got.Kind() != KindIPv6 {
		t.Fatalf("IPKey mismatch: %+v", got)
	}
	str, err := ParseKey("sess-abc")
	if err != nil || str.Kind() != KindString {
		t.Fatalf("string parse: %+v err=%v", str, err)
	}
	if _, err := ParseKey(""); err == nil {
		t.Fatal("empty key must fail")
	}
}

func TestLRUEvictionOrder(t *testing.T) {
	tbl, _ := newTestTable(t, 3, 0)
	k1 := StringKey("k1")
	k2 := StringKey("k2")
	k3 := StringKey("k3")
	k4 := StringKey("k4")

	var evicted []Key
	tbl.OnEvict = func(k Key) { evicted = append(evicted, k) }

	for _, k := range []Key{k1, k2, k3} {
		if _, _, err := tbl.IncrGPC(k, 1); err != nil {
			t.Fatal(err)
		}
	}
	// Touch k1 so k2 becomes the LRU victim.
	tbl.Get(k1)
	if _, _, err := tbl.IncrGPC(k4, 1); err != nil {
		t.Fatal(err)
	}
	if tbl.Len() != 3 {
		t.Fatalf("Len = %d, want 3", tbl.Len())
	}
	if tbl.Get(k2) != nil {
		t.Fatal("k2 should have been evicted as LRU victim")
	}
	if len(evicted) != 1 || evicted[0] != k2 {
		t.Fatalf("evicted = %v, want [k2]", evicted)
	}
	for _, k := range []Key{k1, k3, k4} {
		if tbl.Get(k) == nil {
			t.Fatalf("%s should still be present", k)
		}
	}
}

func TestTTLExpiry(t *testing.T) {
	tbl, clock := newTestTable(t, 8, 5*time.Second)
	k := StringKey("session-1")
	if _, _, err := tbl.IncrGPC(k, 7); err != nil {
		t.Fatal(err)
	}
	clock.Advance(4 * time.Second)
	if tbl.Get(k) == nil {
		t.Fatal("entry should still be alive at 4s")
	}
	// Activity refreshes the deadline.
	if _, _, err := tbl.Touch(k); err != nil {
		t.Fatal(err)
	}
	clock.Advance(4 * time.Second)
	if tbl.Get(k) == nil {
		t.Fatal("entry should survive after TTL refresh")
	}
	clock.Advance(2 * time.Second)
	if tbl.Get(k) != nil {
		t.Fatal("entry should be expired")
	}
	if got := tbl.Sweep(); len(got) != 1 || got[0] != k {
		t.Fatalf("Sweep = %v, want [session-1]", got)
	}
}

func TestMultiSourceAggregationAndLWW(t *testing.T) {
	tbl, clock := newTestTable(t, 16, 0)
	k := StringKey("shared")

	if _, _, err := tbl.IncrGPC(k, 5); err != nil {
		t.Fatal(err)
	}
	if _, _, err := tbl.SetServer(k, "srv-local"); err != nil {
		t.Fatal(err)
	}

	remote := Shard{
		K:          k,
		Source:     "node-b",
		Version:    1,
		GPC0:       3,
		ConnCur:    2,
		ServerID:   "srv-b",
		ServerTick: clock.Now().UnixMilli() + 1000,
	}
	if res, err := tbl.MergeShard(remote); err != nil || !res.Applied {
		t.Fatalf("MergeShard applied=%v err=%v", res.Applied, err)
	}

	view := tbl.Get(k)
	if view == nil {
		t.Fatal("missing aggregated view")
	}
	if view.GPC0 != 8 {
		t.Fatalf("GPC0 = %d, want 8 (sum of shards)", view.GPC0)
	}
	if view.ConnCur != 2 {
		t.Fatalf("ConnCur = %d, want 2", view.ConnCur)
	}
	if view.ServerID != "srv-b" || view.ServerNode != "node-b" {
		t.Fatalf("LWW server = %q from %v, want srv-b/node-b", view.ServerID, view.ServerNode)
	}
	if view.ShardCount != 2 {
		t.Fatalf("ShardCount = %d, want 2", view.ShardCount)
	}

	// A re-delivered stale shard must be ignored.
	stale := remote
	if res, err := tbl.MergeShard(stale); err != nil || res.Applied {
		t.Fatalf("stale shard must be ignored, got %+v err=%v", res, err)
	}

	// Idempotent re-apply of a newer version still converges.
	remote.Version = 2
	remote.GPC0 = 10
	if res, err := tbl.MergeShard(remote); err != nil || !res.Applied {
		t.Fatalf("newer shard must apply, got %+v err=%v", res, err)
	}
	if got := tbl.Get(k).GPC0; got != 15 {
		t.Fatalf("GPC0 after update = %d, want 15", got)
	}
}

func TestRateAcrossShards(t *testing.T) {
	tbl, clock := newTestTable(t, 8, 0)
	k := StringKey("rate-key")

	for i := 0; i < 20; i++ {
		if _, _, err := tbl.ObserveHTTP(k); err != nil {
			t.Fatal(err)
		}
	}

	remote := Shard{K: k, Source: "node-b", Version: 1, Rates: map[time.Duration]FreqCtr{}}
	ctr := newFreqCtr(time.Second, clock.Now().UnixMilli())
	for i := 0; i < 30; i++ {
		ctr.observe(clock.Now())
	}
	remote.Rates[time.Second] = ctr
	if _, err := tbl.MergeShard(remote); err != nil {
		t.Fatal(err)
	}

	view := tbl.Get(k)
	// 50 events across two sources inside the first second => 50/s.
	if got := view.Rates[time.Second]; abs(got-50.0) > eps {
		t.Fatalf("aggregated rate = %v, want 50/s", got)
	}
}

func TestConnCurPerSourceSum(t *testing.T) {
	tbl, clock := newTestTable(t, 8, 0)
	k := StringKey("vip-conn")

	if _, _, err := tbl.SetConn(k, 4); err != nil {
		t.Fatal(err)
	}
	remote := Shard{
		K:          k,
		Source:     "node-b",
		Version:    1,
		ConnCur:    6,
		ConnTickMs: clock.Now().UnixMilli(),
	}
	if _, err := tbl.MergeShard(remote); err != nil {
		t.Fatal(err)
	}
	view := tbl.Get(k)
	if view.ConnCur != 10 {
		t.Fatalf("ConnCur = %d, want 10 (4 local + 6 remote)", view.ConnCur)
	}

	// A newer per-source gauge replaces that source's value, not the sum.
	remote.Version = 2
	remote.ConnCur = 2
	if _, err := tbl.MergeShard(remote); err != nil {
		t.Fatal(err)
	}
	if got := tbl.Get(k).ConnCur; got != 6 {
		t.Fatalf("ConnCur = %d, want 6 after gauge update", got)
	}
}

func abs(x float64) float64 {
	if x < 0 {
		return -x
	}
	return x
}
