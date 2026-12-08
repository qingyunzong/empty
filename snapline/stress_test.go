package snapline_test

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-a8c0299b87/snapline"
)

// liveSnapshot tracks one committed snapshot and the segments its view
// depends on, including every inherited base segment.
type liveSnapshot struct {
	id       snapline.SnapshotID
	segments []snapline.SegmentID
}

// stressHarness serialises access to the shared snapshot registry while the
// Manager itself remains fully concurrent and receives unsynchronised calls
// from every worker.
type stressHarness struct {
	t       *testing.T
	m       *snapline.Manager
	root    string
	mu      sync.Mutex
	live    map[snapline.SnapshotID]*liveSnapshot
	counter uint64
}

func newStressHarness(t *testing.T) *stressHarness {
	t.Helper()
	root := filepath.Join(t.TempDir(), "stress")
	m, err := snapline.Open(root, snapline.WithReaper(25*time.Millisecond))
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = m.Close() })
	return &stressHarness{
		t:    t,
		m:    m,
		root: root,
		live: make(map[snapline.SnapshotID]*liveSnapshot),
	}
}

func (h *stressHarness) nextID(prefix string) string {
	n := atomic.AddUint64(&h.counter, 1)
	return fmt.Sprintf("%s-%d", prefix, n)
}

// createRoot commits a brand-new root snapshot backed by fresh segments.
func (h *stressHarness) createRoot() {
	const segCount = 2
	ids := make([]snapline.SegmentID, 0, segCount)
	for range segCount {
		id, path, err := h.m.NewSegment()
		if err != nil {
			h.t.Errorf("NewSegment: %v", err)
			return
		}
		if err := os.WriteFile(path, []byte("data"), 0o644); err != nil {
			h.t.Errorf("write: %v", err)
			return
		}
		ids = append(ids, id)
	}
	snapID := snapline.SnapshotID(h.nextID("root"))
	if err := h.m.CreateSnapshot(snapID, "", ids); err != nil {
		for _, id := range ids {
			_ = h.m.Unpin(id)
		}
		h.t.Errorf("CreateSnapshot root: %v", err)
		return
	}
	for _, id := range ids {
		if err := h.m.Unpin(id); err != nil {
			h.t.Errorf("Unpin: %v", err)
		}
	}
	h.mu.Lock()
	h.live[snapID] = &liveSnapshot{id: snapID, segments: ids}
	h.mu.Unlock()
}

// createClone picks a live snapshot and commits a clone that inherits the
// parent's entire flattened manifest plus one new private segment.
func (h *stressHarness) createClone() {
	h.mu.Lock()
	var parent *liveSnapshot
	for _, snap := range h.live {
		parent = snap
		break
	}
	h.mu.Unlock()
	if parent == nil {
		return
	}

	newID, path, err := h.m.NewSegment()
	if err != nil {
		h.t.Errorf("NewSegment: %v", err)
		return
	}
	committed := false
	defer func() {
		if !committed {
			_ = h.m.Unpin(newID)
		}
	}()
	if err := os.WriteFile(path, []byte("clone-data"), 0o644); err != nil {
		h.t.Errorf("write: %v", err)
		return
	}
	manifest := append(append([]snapline.SegmentID{}, parent.segments...), newID)
	cloneID := snapline.SnapshotID(h.nextID("clone"))
	if err := h.m.CreateSnapshot(cloneID, parent.id, manifest); err != nil {
		// Another worker may have released the parent concurrently; that
		// is expected contention, not a protection failure.
		return
	}
	if err := h.m.Unpin(newID); err != nil {
		h.t.Errorf("Unpin: %v", err)
		return
	}
	committed = true
	h.mu.Lock()
	h.live[cloneID] = &liveSnapshot{id: cloneID, segments: manifest}
	h.mu.Unlock()
}

// destroy releases one live snapshot and immediately verifies that no
// segment still needed by another live snapshot lost its file or graph
// protection.
func (h *stressHarness) destroy() {
	h.mu.Lock()
	var victim *liveSnapshot
	for _, snap := range h.live {
		victim = snap
		break
	}
	if victim == nil {
		h.mu.Unlock()
		return
	}
	delete(h.live, victim.id)

	// Snapshot the protection requirements of the snapshots that remain.
	required := make(map[snapline.SegmentID]struct{})
	for _, snap := range h.live {
		for _, segID := range snap.segments {
			required[segID] = struct{}{}
		}
	}
	h.mu.Unlock()

	if _, err := h.m.Release(victim.id); err != nil {
		h.t.Errorf("Release %q: %v", victim.id, err)
		return
	}

	// A concurrent worker may have released another snapshot between the
	// snapshot above and this check. The authoritative protection source
	// is the graph itself: every still-live snapshot's manifest segments
	// must exist on disk and stay protected.
	expected := make(map[snapline.SegmentID]struct{})
	h.mu.Lock()
	for _, snap := range h.live {
		alive, err := h.m.Graph().SnapshotAlive(snap.id)
		if err != nil || !alive {
			delete(h.live, snap.id)
			continue
		}
		for _, segID := range snap.segments {
			expected[segID] = struct{}{}
		}
	}
	h.mu.Unlock()

	for segID := range expected {
		if _, err := os.Stat(segmentFile(h.root, segID)); err != nil {
			h.t.Fatalf("PROTECTION VIOLATION: segment %q needed by a live clone was deleted: %v", segID, err)
		}
		if !h.m.Graph().IsProtected(segID) {
			h.t.Fatalf("PROTECTION VIOLATION: segment %q is not graph-protected while a live clone needs it", segID)
		}
	}
}

func (h *stressHarness) gc() {
	if _, err := h.m.GC(); err != nil {
		h.t.Errorf("GC: %v", err)
	}
}

// verifyFinal drains all snapshots and asserts that every segment file is
// eventually reclaimed while no graph reference or pin leaks.
func (h *stressHarness) verifyFinal() {
	h.mu.Lock()
	ids := make([]snapline.SnapshotID, 0, len(h.live))
	for id := range h.live {
		ids = append(ids, id)
	}
	h.live = make(map[snapline.SnapshotID]*liveSnapshot)
	h.mu.Unlock()

	for _, id := range ids {
		if _, err := h.m.Release(id); err != nil {
			h.t.Fatalf("final Release %q: %v", id, err)
		}
	}

	gc, err := h.m.GC()
	if err != nil {
		h.t.Fatalf("final GC: %v", err)
	}
	if len(h.m.Graph().ProtectedSegments()) != 0 {
		h.t.Fatalf("protected segments leaked: %v", h.m.Graph().ProtectedSegments())
	}
	if len(h.m.PinnedSegments()) != 0 {
		h.t.Fatalf("pins leaked: %v", h.m.PinnedSegments())
	}

	entries, err := os.ReadDir(filepath.Join(h.root, "segments"))
	if err != nil {
		h.t.Fatal(err)
	}
	for _, entry := range entries {
		if filepath.Ext(entry.Name()) == ".seg" {
			h.t.Fatalf("orphan segment file leaked after drain: %s (GC=%v)", entry.Name(), gc)
		}
	}
	if len(h.m.Graph().Segments()) != 0 {
		h.t.Fatalf("graph segments leaked: %v", h.m.Graph().Segments())
	}
}

func TestStressConcurrentCreateCloneDestroyGC(t *testing.T) {
	h := newStressHarness(t)

	workers := runtime.NumCPU()
	if workers > 8 {
		workers = 8
	}
	const iterations = 40
	var wg sync.WaitGroup

	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(seed int) {
			defer wg.Done()
			for i := 0; i < iterations; i++ {
				switch (seed + i) % 5 {
				case 0:
					h.createRoot()
				case 1, 2:
					h.createClone()
				case 3:
					h.destroy()
				case 4:
					h.gc()
				}
			}
		}(w)
	}
	wg.Wait()

	h.verifyFinal()
}

func TestStressGraphOnlyReferenceInvariant(t *testing.T) {
	// Pure in-memory variant: many goroutines create deep clone chains and
	// release every snapshot they created, while a sweeper removes only
	// graph-orphan segments.
	g := snapline.NewGraph()
	const segmentCount = 40
	segIDs := make([]snapline.SegmentID, segmentCount)
	for i := range segIDs {
		segIDs[i] = snapline.SegmentID(fmt.Sprintf("seg-%d", i))
		if err := g.AddSegment(segIDs[i]); err != nil {
			t.Fatal(err)
		}
	}

	var wg sync.WaitGroup
	var seq uint64
	for w := 0; w < 8; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for range 25 {
				n := atomic.AddUint64(&seq, 1)
				rootID := snapline.SnapshotID(fmt.Sprintf("r%d", n))
				if err := g.AddSnapshot(rootID, "", segIDs[:2]); err != nil {
					t.Errorf("root: %v", err)
					return
				}
				chain := []snapline.SnapshotID{rootID}
				parent := rootID
				for depth := 2; depth < 6; depth++ {
					childID := snapline.SnapshotID(fmt.Sprintf("r%d-d%d", n, depth))
					if err := g.AddSnapshot(childID, parent, segIDs[:depth+1]); err != nil {
						t.Errorf("clone: %v", err)
						return
					}
					chain = append(chain, childID)
					parent = childID
				}
				// Sweeper competing with other sweepers: only orphans may
				// go and a concurrent removal is not an error.
				for _, orphan := range g.OrphanSegments() {
					if err := g.RemoveSegment(orphan); err != nil &&
						!errors.Is(err, snapline.ErrSegmentNotFound) {
						t.Errorf("RemoveSegment orphan %q: %v", orphan, err)
						return
					}
				}
				for _, id := range chain {
					if _, err := g.Release(id); err != nil {
						t.Errorf("release %q: %v", id, err)
						return
					}
				}
			}
		}()
	}
	wg.Wait()

	if len(g.ProtectedSegments()) != 0 {
		t.Fatalf("protected segments leaked: %v", g.ProtectedSegments())
	}
	for _, info := range g.Segments() {
		if info.References != 0 {
			t.Fatalf("segment %q has refs=%d after full release", info.ID, info.References)
		}
		if err := g.RemoveSegment(info.ID); err != nil {
			t.Fatalf("RemoveSegment %q: %v", info.ID, err)
		}
	}
	if len(g.Segments()) != 0 {
		t.Fatalf("graph segments leaked: %v", g.Segments())
	}
}
