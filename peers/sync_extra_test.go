package peers

import (
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-997a4e951a/sticktable"
)

// TestConcurrentWritesAggregate exercises the engine under real goroutine
// contention (run under -race): per-source shards must sum without loss.
func TestConcurrentWritesAggregate(t *testing.T) {
	h := newHarness(t, "a", "b")
	h.connect("a", "b")
	if err := h.engines["a"].AddPeer("b", false); err != nil {
		t.Fatal(err)
	}

	k := sticktable.StringKey("hot-key")
	const writers, perWriter = 8, 200
	var wg sync.WaitGroup
	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < perWriter; i++ {
				if err := h.engines["a"].IncrGPC(k, 1); err != nil {
					t.Errorf("IncrGPC: %v", err)
					return
				}
			}
		}()
	}
	wg.Wait()

	want := int64(writers * perWriter)
	waitFor(t, "counter converges on both nodes", func() bool {
		va := h.engines["a"].Table().Get(k)
		vb := h.engines["b"].Table().Get(k)
		return va != nil && vb != nil && va.GPC0 == want && vb.GPC0 == want
	})
}

// TestForcedReTeachingWhenLogPruned verifies a peer that falls behind the
// retained log window is re-taught with a full snapshot.
func TestForcedReTeachingWhenLogPruned(t *testing.T) {
	h := newHarness(t, "a", "b")
	h.connect("a", "b")
	if err := h.engines["a"].AddPeer("b", false); err != nil {
		t.Fatal(err)
	}

	k1 := sticktable.StringKey("k1")
	if err := h.engines["a"].IncrGPC(k1, 1); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "first update synced", func() bool {
		return h.engines["b"].Table().Get(k1) != nil
	})

	// Take b offline and age the log past its retention window.
	h.mesh.Disconnect("a", "b")
	if err := h.engines["a"].DisconnectPeer("b"); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < h.engines["a"].log.limit+16; i++ {
		if err := h.engines["a"].IncrGPC(sticktable.StringKey("bulk"), 1); err != nil {
			t.Fatal(err)
		}
	}
	// The offline peer must not block log garbage collection.
	h.engines["a"].log.prune(h.engines["a"].logNextID() - 1)

	h.connect("a", "b")
	if err := h.engines["a"].ReconnectPeer("b"); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "re-teach snapshot completes", func() bool {
		for _, st := range h.engines["a"].Peers() {
			if st.NodeID == "b" {
				return !st.Teaching && st.Online
			}
		}
		return false
	})
	waitFor(t, "b converges to a's table", func() bool {
		return h.engines["b"].Table().Get(k1) != nil &&
			h.engines["b"].Table().Get(sticktable.StringKey("bulk")) != nil
	})

	// Incremental streaming works again after the snapshot.
	if err := h.engines["a"].IncrGPC(k1, 2); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "incremental after re-teach", func() bool {
		v := h.engines["b"].Table().Get(k1)
		return v != nil && v.GPC0 == 3
	})
}

// TestLWWServerBinding verifies the overwrite-style ServerID property is
// resolved by timestamp with a deterministic NodeID tie-break.
func TestLWWServerBinding(t *testing.T) {
	h := newHarness(t, "a", "b")
	h.connect("a", "b")
	if err := h.engines["a"].AddPeer("b", false); err != nil {
		t.Fatal(err)
	}

	k := sticktable.StringKey("sticky")
	h.clock.Advance(time.Second)
	if err := h.engines["a"].SetServer(k, "srv-a"); err != nil {
		t.Fatal(err)
	}
	h.clock.Advance(time.Second)
	if err := h.engines["b"].SetServer(k, "srv-b"); err != nil {
		t.Fatal(err)
	}
	waitFor(t, "newer timestamp wins on both nodes", func() bool {
		va := h.engines["a"].Table().Get(k)
		vb := h.engines["b"].Table().Get(k)
		return va != nil && vb != nil &&
			va.ServerID == "srv-b" && vb.ServerID == "srv-b" &&
			va.ServerNode == "b" && vb.ServerNode == "b"
	})

	// An older rebinding arriving late must not overwrite the winner.
	stale := sticktable.Shard{
		K:          k,
		Source:     "a",
		Version:    99,
		ServerID:   "srv-old",
		ServerTick: h.clock.Now().UnixMilli() - 5000,
	}
	if _, err := h.engines["b"].Table().MergeShard(stale); err != nil {
		t.Fatal(err)
	}
	if got := h.engines["b"].Table().Get(k).ServerID; got != "srv-b" {
		t.Fatalf("late stale write won: %s", got)
	}
}
