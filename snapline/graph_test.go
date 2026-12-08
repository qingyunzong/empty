package snapline

import (
	"errors"
	"fmt"
	"sync"
	"testing"
)

func mustAddSegments(t *testing.T, g *Graph, ids ...SegmentID) {
	t.Helper()
	for _, id := range ids {
		if err := g.AddSegment(id); err != nil {
			t.Fatalf("AddSegment(%q): %v", id, err)
		}
	}
}

func buildChain(t *testing.T) *Graph {
	t.Helper()
	g := NewGraph()
	mustAddSegments(t, g, "s0", "s1", "s2", "s3")

	if err := g.AddSnapshot("root", "", []SegmentID{"s0"}); err != nil {
		t.Fatalf("AddSnapshot root: %v", err)
	}
	if err := g.AddSnapshot("clone1", "root", []SegmentID{"s0", "s1"}); err != nil {
		t.Fatalf("AddSnapshot clone1: %v", err)
	}
	if err := g.AddSnapshot("clone2", "clone1", []SegmentID{"s0", "s1", "s2"}); err != nil {
		t.Fatalf("AddSnapshot clone2: %v", err)
	}
	if err := g.AddSnapshot("clone3", "clone2", []SegmentID{"s0", "s1", "s2", "s3"}); err != nil {
		t.Fatalf("AddSnapshot clone3: %v", err)
	}
	return g
}

func TestGraphReferenceCounts(t *testing.T) {
	g := buildChain(t)

	wantRefs := map[SegmentID]int{
		"s0": 4,
		"s1": 3,
		"s2": 2,
		"s3": 1,
	}
	for id, want := range wantRefs {
		got, err := g.ReferenceCount(id)
		if err != nil {
			t.Fatalf("ReferenceCount(%q): %v", id, err)
		}
		if got != want {
			t.Errorf("ReferenceCount(%q) = %d, want %d", id, got, want)
		}
		if !g.IsProtected(id) {
			t.Errorf("segment %q should be protected", id)
		}
	}

	info, err := g.Segment("s0")
	if err != nil {
		t.Fatalf("Segment(s0): %v", err)
	}
	if len(info.Referrers) != 4 {
		t.Errorf("s0 referrers = %v, want 4 entries", info.Referrers)
	}

	lineage, err := g.Lineage("clone3")
	if err != nil {
		t.Fatalf("Lineage: %v", err)
	}
	wantChain := []SnapshotID{"clone3", "clone2", "clone1", "root"}
	if fmt.Sprint(lineage) != fmt.Sprint(wantChain) {
		t.Errorf("Lineage = %v, want %v", lineage, wantChain)
	}
}

func TestGraphProtectsBaseSegmentsWhileCloneAlive(t *testing.T) {
	g := buildChain(t)

	// Releasing the root must not orphan s0: three live clones still
	// reference it. This is the exact regression the package prevents.
	orphaned, err := g.Release("root")
	if err != nil {
		t.Fatalf("Release(root): %v", err)
	}
	if len(orphaned) != 0 {
		t.Fatalf("Release(root) orphaned %v, want nothing", orphaned)
	}
	if refs, _ := g.ReferenceCount("s0"); refs != 3 {
		t.Fatalf("s0 refs after root release = %d, want 3", refs)
	}
	if err := g.RemoveSegment("s0"); err == nil {
		t.Fatal("RemoveSegment(s0) succeeded while clones reference it")
	} else {
		var refErr *ReferenceError
		if !errors.As(err, &refErr) {
			t.Fatalf("RemoveSegment error = %T, want *ReferenceError", err)
		}
	}

	// Releasing clone1 then clone2 still leaves s0/s1 protected by clone3.
	if _, err := g.Release("clone1"); err != nil {
		t.Fatalf("Release(clone1): %v", err)
	}
	if _, err := g.Release("clone2"); err != nil {
		t.Fatalf("Release(clone2): %v", err)
	}
	if refs, _ := g.ReferenceCount("s0"); refs != 1 {
		t.Fatalf("s0 refs = %d, want 1", refs)
	}

	// Releasing the final clone must cascade-reclaim every segment.
	orphaned, err = g.Release("clone3")
	if err != nil {
		t.Fatalf("Release(clone3): %v", err)
	}
	wantOrphans := []SegmentID{"s0", "s1", "s2", "s3"}
	if fmt.Sprint(orphaned) != fmt.Sprint(wantOrphans) {
		t.Fatalf("final cascade orphans = %v, want %v", orphaned, wantOrphans)
	}
	for _, id := range wantOrphans {
		if err := g.RemoveSegment(id); err != nil {
			t.Fatalf("RemoveSegment(%q): %v", id, err)
		}
	}
	if len(g.OrphanSegments()) != 0 || len(g.Segments()) != 0 {
		t.Fatal("graph should hold no segments after full cleanup")
	}
}

func TestGraphReleaseCascadeWithPreReleasedAncestors(t *testing.T) {
	g := buildChain(t)

	// Release deepest clone first, then the rest in reverse order; the
	// last release must still reclaim everything via ancestor cascade.
	for _, id := range []SnapshotID{"clone3", "clone2", "clone1"} {
		if _, err := g.Release(id); err != nil {
			t.Fatalf("Release(%q): %v", id, err)
		}
	}
	if refs, _ := g.ReferenceCount("s0"); refs != 1 {
		t.Fatalf("s0 refs = %d, want 1 (root still alive)", refs)
	}
	orphaned, err := g.Release("root")
	if err != nil {
		t.Fatalf("Release(root): %v", err)
	}
	if fmt.Sprint(orphaned) != "[s0]" {
		t.Fatalf("root release orphans = %v, want [s0]", orphaned)
	}
	// Every segment became orphaned across the chain of releases and must
	// now be removable, proving the full cascade was accounted for.
	allOrphans := g.OrphanSegments()
	if len(allOrphans) != 4 {
		t.Fatalf("OrphanSegments = %v, want all 4 segments", allOrphans)
	}
}

func TestGraphBranchIndependentProtection(t *testing.T) {
	g := NewGraph()
	mustAddSegments(t, g, "base", "a", "b")
	if err := g.AddSnapshot("root", "", []SegmentID{"base"}); err != nil {
		t.Fatal(err)
	}
	if err := g.AddSnapshot("branchA", "root", []SegmentID{"base", "a"}); err != nil {
		t.Fatal(err)
	}
	if err := g.AddSnapshot("branchB", "root", []SegmentID{"base", "b"}); err != nil {
		t.Fatal(err)
	}

	if _, err := g.Release("branchA"); err != nil {
		t.Fatal(err)
	}
	if g.IsProtected("a") {
		t.Fatal("segment a must be unprotected after branchA release")
	}
	if !g.IsProtected("b") {
		t.Fatal("segment b must stay protected by branchB")
	}
	if !g.IsProtected("base") {
		t.Fatal("base segment must stay protected by root and branchB")
	}

	orphaned, err := g.Release("branchB")
	if err != nil {
		t.Fatal(err)
	}
	if fmt.Sprint(orphaned) != "[b]" {
		t.Fatalf("branchB orphans = %v, want [b]", orphaned)
	}
	if _, err := g.Release("root"); err != nil {
		t.Fatal(err)
	}
}

func TestGraphValidationErrors(t *testing.T) {
	g := NewGraph()
	mustAddSegments(t, g, "s0")
	if err := g.AddSnapshot("root", "", []SegmentID{"s0"}); err != nil {
		t.Fatal(err)
	}

	cases := []struct {
		name string
		err  error
		fn   func() error
	}{
		{"duplicate snapshot", ErrSnapshotExists, func() error {
			return g.AddSnapshot("root", "", []SegmentID{"s0"})
		}},
		{"empty manifest", ErrEmptySnapshot, func() error {
			return g.AddSnapshot("other", "", nil)
		}},
		{"unknown manifest segment", ErrManifestSegmentMissing, func() error {
			return g.AddSnapshot("other", "", []SegmentID{"missing"})
		}},
		{"unknown parent", ErrParentNotFound, func() error {
			return g.AddSnapshot("other", "ghost", []SegmentID{"s0"})
		}},
		{"duplicate segment", ErrSegmentExists, func() error {
			return g.AddSegment("s0")
		}},
	}
	for _, tc := range cases {
		if err := tc.fn(); !errors.Is(err, tc.err) {
			t.Errorf("%s: error = %v, want %v", tc.name, err, tc.err)
		}
	}

	if _, err := g.Release("root"); err != nil {
		t.Fatal(err)
	}
	if !errors.Is(g.AddSnapshot("late", "root", []SegmentID{"s0"}), ErrParentReleased) {
		t.Fatal("cloning a released parent must fail with ErrParentReleased")
	}
	if _, err := g.Release("root"); !errors.Is(err, ErrSnapshotReleased) {
		t.Fatalf("double release error = %v, want ErrSnapshotReleased", err)
	}

	alive, err := g.SnapshotAlive("root")
	if err != nil || alive {
		t.Fatalf("SnapshotAlive = %v, %v; want false, nil", alive, err)
	}
	info, err := g.Snapshot("root")
	if err != nil || info.Alive {
		t.Fatalf("released snapshot info = %+v, %v", info, err)
	}
}

func TestGraphConcurrentReleasesAndRefs(t *testing.T) {
	g := NewGraph()
	const n = 200
	segments := make([]SegmentID, n)
	for i := range segments {
		segments[i] = SegmentID(fmt.Sprintf("s%d", i))
	}
	mustAddSegments(t, g, segments...)

	if err := g.AddSnapshot("root", "", segments[:1]); err != nil {
		t.Fatal(err)
	}
	// Every clone references the shared base s0 plus one private segment.
	for i := 1; i < n; i++ {
		manifest := []SegmentID{"s0", segments[i]}
		if err := g.AddSnapshot(SnapshotID(fmt.Sprintf("c%d", i)), "root", manifest); err != nil {
			t.Fatal(err)
		}
	}

	var wg sync.WaitGroup
	for i := 1; i < n; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			if _, err := g.Release(SnapshotID(fmt.Sprintf("c%d", i))); err != nil {
				t.Errorf("release c%d: %v", i, err)
			}
		}(i)
	}

	// Readers hammering protection state concurrently must never observe
	// an inconsistent reference count.
	stop := make(chan struct{})
	var readerWG sync.WaitGroup
	readerWG.Add(1)
	go func() {
		defer readerWG.Done()
		for {
			select {
			case <-stop:
				return
			default:
				if refs, err := g.ReferenceCount("s0"); err != nil || refs < 1 {
					t.Errorf("base s0 refs = %d, err = %v; must stay >= 1 while root alive", refs, err)
					return
				}
			}
		}
	}()

	wg.Wait()
	close(stop)
	readerWG.Wait()

	if refs, _ := g.ReferenceCount("s0"); refs != 1 {
		t.Fatalf("s0 refs after all clones gone = %d, want 1", refs)
	}
	if _, err := g.Release("root"); err != nil {
		t.Fatal(err)
	}
	if len(g.ProtectedSegments()) != 0 {
		t.Fatalf("protected segments remain: %v", g.ProtectedSegments())
	}
}
