package peers

import (
	"testing"
	"time"

	"prescreen.local/ps-997a4e951a/sticktable"
)

type harness struct {
	mesh    *Mesh
	clock   *sticktable.MockClock
	engines map[sticktable.NodeID]*Engine
	periods []time.Duration
}

func newHarness(t *testing.T, ids ...sticktable.NodeID) *harness {
	return newHarnessCap(t, 128, []time.Duration{time.Second, 10 * time.Second}, ids...)
}

func newHarnessCap(t *testing.T, capacity int, periods []time.Duration, ids ...sticktable.NodeID) *harness {
	t.Helper()
	h := &harness{
		mesh:    NewMesh(),
		clock:   sticktable.NewMockClock(time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)),
		engines: map[sticktable.NodeID]*Engine{},
		periods: periods,
	}
	for _, id := range ids {
		e, err := NewEngine(EngineConfig{
			NodeID:        id,
			Capacity:      capacity,
			RatePeriods:   periods,
			Clock:         h.clock,
			Transport:     h.mesh,
			FlushInterval: 5 * time.Millisecond,
			SweepInterval: time.Hour,
		})
		if err != nil {
			t.Fatalf("NewEngine(%s): %v", id, err)
		}
		e.Start()
		h.engines[id] = e
		h.mesh.Register(e)
	}
	t.Cleanup(func() {
		for _, e := range h.engines {
			_ = e.Close()
		}
	})
	return h
}

func (h *harness) connect(a, b sticktable.NodeID) {
	h.mesh.Connect(a, b)
}

// waitFor polls cond against the real wall clock; the mock clock only governs
// stick-table time, while goroutine scheduling still needs real sleeps.
func waitFor(t *testing.T, what string, cond func() bool) {
	if t != nil {
		t.Helper()
	}
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		if cond() {
			return
		}
		time.Sleep(2 * time.Millisecond)
	}
	if t != nil {
		t.Fatalf("timed out waiting for: %s", what)
	}
	panic("timed out waiting for: " + what)
}

func (h *harness) drained(src sticktable.NodeID) bool {
	e := h.engines[src]
	next, _, _ := e.log.stats()
	for _, st := range e.Peers() {
		if !st.Online {
			continue
		}
		if st.Teaching || st.AckedID < next-1 {
			return false
		}
	}
	return h.mesh.queuedCount(src) == 0
}

func (h *harness) waitDrained(src sticktable.NodeID) {
	waitFor(nil, "drain "+string(src), func() bool { return h.drained(src) })
}

func TestReconnectResumesFromAckWatermark(t *testing.T) {
	h := newHarness(t, "a", "b")
	h.connect("a", "b")
	if err := h.engines["a"].AddPeer("b", false); err != nil {
		t.Fatal(err)
	}

	k := sticktable.StringKey("flow-1")
	for i := 0; i < 5; i++ {
		if err := h.engines["a"].IncrGPC(k, 1); err != nil {
			t.Fatal(err)
		}
	}
	waitFor(t, "initial sync", func() bool {
		v := h.engines["b"].Table().Get(k)
		return v != nil && v.GPC0 == 5
	})
	waitFor(t, "b ack watermark", func() bool {
		for _, st := range h.engines["a"].Peers() {
			if st.NodeID == "b" && st.AckedID == 5 && !st.Teaching {
				return true
			}
		}
		return false
	})

	// Partition the link; local writes keep accumulating on a.
	h.mesh.Disconnect("a", "b")
	if err := h.engines["a"].DisconnectPeer("b"); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 3; i++ {
		if err := h.engines["a"].IncrGPC(k, 1); err != nil {
			t.Fatal(err)
		}
	}
	time.Sleep(20 * time.Millisecond)
	if got := h.engines["b"].Table().Get(k).GPC0; got != 5 {
		t.Fatalf("b saw updates while partitioned: GPC0=%d", got)
	}

	// Reconnect: b must resume incrementally, without a full re-teach.
	h.connect("a", "b")
	if err := h.engines["a"].ReconnectPeer("b"); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "incremental catch-up", func() bool {
		v := h.engines["b"].Table().Get(k)
		return v != nil && v.GPC0 == 8
	})
	for _, st := range h.engines["a"].Peers() {
		if st.NodeID == "b" && st.Teaching {
			t.Fatal("reconnect must not trigger a full teaching snapshot")
		}
	}
}

func TestLRUEvictionReplicates(t *testing.T) {
	// Capacity 3 on both nodes so the victim is identical everywhere.
	h := newHarnessCap(t, 3, []time.Duration{time.Second, 10 * time.Second}, "a", "b")
	h.connect("a", "b")
	if err := h.engines["a"].AddPeer("b", true); err != nil {
		t.Fatal(err)
	}

	keys := []sticktable.Key{
		sticktable.StringKey("k1"),
		sticktable.StringKey("k2"),
		sticktable.StringKey("k3"),
	}
	for _, k := range keys {
		if err := h.engines["a"].IncrGPC(k, 1); err != nil {
			t.Fatal(err)
		}
	}
	waitFor(t, "initial three keys", func() bool {
		return h.engines["b"].Table().Len() == 3
	})

	// A fourth key forces k1 (the LRU tail) out on a; the purge replicates.
	k4 := sticktable.StringKey("k4")
	if err := h.engines["a"].IncrGPC(k4, 1); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "eviction propagated to b", func() bool {
		return h.engines["b"].Table().Get(keys[0]) == nil &&
			h.engines["b"].Table().Get(k4) != nil &&
			h.engines["b"].Table().Len() == 3
	})
	if h.engines["a"].Table().Get(keys[0]) != nil {
		t.Fatal("a should also have evicted k1")
	}
}

func TestMultiNodeAggregatedRate(t *testing.T) {
	// Long windows keep all 63 events inside the current period, so the
	// expected rate is an exact events-per-second count regardless of
	// goroutine scheduling latency.
	periods := []time.Duration{time.Hour, 6 * time.Hour}
	h := newHarnessCap(t, 128, periods, "a", "b", "c")
	h.connect("a", "b")
	h.connect("a", "c")
	h.connect("b", "c")
	if err := h.engines["a"].AddPeer("b", false); err != nil {
		t.Fatal(err)
	}
	if err := h.engines["a"].AddPeer("c", false); err != nil {
		t.Fatal(err)
	}
	// Full mesh: every node streams its own shard to every other node so the
	// per-source rate shards converge globally.
	if err := h.engines["b"].AddPeer("a", false); err != nil {
		t.Fatal(err)
	}
	if err := h.engines["b"].AddPeer("c", false); err != nil {
		t.Fatal(err)
	}
	if err := h.engines["c"].AddPeer("a", false); err != nil {
		t.Fatal(err)
	}
	if err := h.engines["c"].AddPeer("b", false); err != nil {
		t.Fatal(err)
	}

	k := sticktable.StringKey("vip-1")
	// Deterministic interleaving: each node counts requests on the same key;
	// per-source shards must be summed, never overwritten.
	for round := 0; round < 25; round++ {
		if err := h.engines["a"].ObserveHTTP(k); err != nil {
			t.Fatal(err)
		}
		if err := h.engines["b"].ObserveHTTP(k); err != nil {
			t.Fatal(err)
		}
		if round%2 == 0 {
			if err := h.engines["c"].ObserveHTTP(k); err != nil {
				t.Fatal(err)
			}
		}
	}

	// 25 + 25 + 13 = 63 events across three source shards.
	// Rate unit is events per second: 63 events spread over a one-hour
	// window reads 63/3600 while still inside the first period.
	want := 63.0 / time.Hour.Seconds()
	waitFor(t, "global rate on a", func() bool {
		v := h.engines["a"].Table().Get(k)
		return v != nil && closeRate(v.Rates[time.Hour], want)
	})
	waitFor(t, "global rate on b", func() bool {
		v := h.engines["b"].Table().Get(k)
		return v != nil && closeRate(v.Rates[time.Hour], want)
	})
	waitFor(t, "three shards retained", func() bool {
		v := h.engines["a"].Table().Get(k)
		return v != nil && v.ShardCount == 3
	})

	// A late, out-of-order redelivery must not double count.
	v := h.engines["a"].Table().Get(k)
	if v.GPC0 != 0 {
		t.Fatalf("unexpected gpc0: %d", v.GPC0)
	}
	h.waitDrained("a")
	again := h.engines["a"].Table().Get(k)
	if !closeRate(again.Rates[time.Hour], want) {
		t.Fatalf("rate drifted to %v after drain", again.Rates[time.Hour])
	}
}

func TestNewNodeTeachingSnapshot(t *testing.T) {
	h := newHarness(t, "a", "b")
	h.connect("a", "b")

	k1 := sticktable.StringKey("old-1")
	k2 := sticktable.StringKey("old-2")
	if err := h.engines["a"].IncrGPC(k1, 11); err != nil {
		t.Fatal(err)
	}
	if err := h.engines["a"].SetServer(k2, "backend-9"); err != nil {
		t.Fatal(err)
	}

	// b joins after data already exists: full teaching is required.
	if err := h.engines["a"].AddPeer("b", true); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "snapshot delivered", func() bool {
		v1 := h.engines["b"].Table().Get(k1)
		v2 := h.engines["b"].Table().Get(k2)
		return v1 != nil && v1.GPC0 == 11 &&
			v2 != nil && v2.ServerID == "backend-9"
	})

	// Post-teaching writes continue incrementally.
	if err := h.engines["a"].IncrGPC(k1, 4); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "incremental after teaching", func() bool {
		v := h.engines["b"].Table().Get(k1)
		return v != nil && v.GPC0 == 15
	})
	waitFor(t, "teaching flag cleared", func() bool {
		for _, st := range h.engines["a"].Peers() {
			if st.NodeID == "b" {
				return !st.Teaching && st.AckedID >= 3
			}
		}
		return false
	})
}

func closeRate(got, want float64) bool {
	d := got - want
	if d < 0 {
		d = -d
	}
	return d < 1e-9
}
