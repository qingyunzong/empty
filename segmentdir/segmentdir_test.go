package segmentdir

import (
	"os"
	"path/filepath"
	"testing"
)

func newTestDir(t *testing.T, cfg Config) *Directory {
	t.Helper()
	dir := filepath.Join(t.TempDir(), "seg")
	d, err := Open(dir, cfg)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	t.Cleanup(func() { d.Close() })
	return d
}

func TestRegisterAndLookup(t *testing.T) {
	d := newTestDir(t, Config{SyncAlways: true})

	s1, err := d.Register(NewSegment{File: "a.seg", MinKey: []byte("a"), MaxKey: []byte("m"), Size: 10})
	if err != nil {
		t.Fatalf("register: %v", err)
	}
	if s1.ID != 1 {
		t.Fatalf("unexpected id %d", s1.ID)
	}
	if _, err := d.Register(NewSegment{File: "b.seg", MinKey: []byte("f"), MaxKey: []byte("z"), Size: 1}); err != ErrOverlap {
		t.Fatalf("want ErrOverlap, got %v", err)
	}
	s2, err := d.Register(NewSegment{File: "b.seg", MinKey: []byte("n"), MaxKey: []byte("z"), Size: 20})
	if err != nil {
		t.Fatalf("register second: %v", err)
	}

	got, ok := d.Lookup([]byte("g"))
	if !ok || got.ID != s1.ID {
		t.Fatalf("lookup g = %+v ok=%v", got, ok)
	}
	if _, ok := d.Lookup([]byte("n")); !ok {
		t.Fatal("boundary key n not found")
	}
	got, ok = d.Lookup([]byte("z"))
	if !ok || got.ID != s2.ID {
		t.Fatalf("lookup z = %+v ok=%v", got, ok)
	}
	if _, ok := d.Lookup([]byte("zz")); ok {
		t.Fatal("key beyond range must miss")
	}

	active, _ := d.ActiveSegments()
	if len(active) != 2 || active[0].ID != s1.ID || active[1].ID != s2.ID {
		t.Fatalf("active order wrong: %+v", active)
	}
}

func TestInvalidSegments(t *testing.T) {
	d := newTestDir(t, Config{})
	if _, err := d.Register(NewSegment{File: "", MinKey: []byte("a"), MaxKey: []byte("b")}); err == nil {
		t.Fatal("empty file accepted")
	}
	if _, err := d.Register(NewSegment{File: "../escape", MinKey: []byte("a"), MaxKey: []byte("b")}); err == nil {
		t.Fatal("path traversal accepted")
	}
	if _, err := d.Register(NewSegment{File: "x", MinKey: []byte("z"), MaxKey: []byte("a")}); err != ErrInvalid {
		t.Fatalf("want ErrInvalid, got %v", err)
	}
	if _, err := d.Commit(nil, nil); err != ErrInvalid {
		t.Fatalf("empty commit: want ErrInvalid, got %v", err)
	}
}

func TestCommitMergeReplacement(t *testing.T) {
	d := newTestDir(t, Config{SyncAlways: true})
	a, _ := d.Register(NewSegment{File: "a", MinKey: []byte("a"), MaxKey: []byte("c")})
	b, _ := d.Register(NewSegment{File: "b", MinKey: []byte("d"), MaxKey: []byte("f")})
	c, _ := d.Register(NewSegment{File: "c", MinKey: []byte("g"), MaxKey: []byte("i")})

	// Merge a+b into one covering segment; c stays. Overlap must be allowed
	// against the removed segments but not against c.
	merged, err := d.Commit(
		[]NewSegment{{File: "m", MinKey: []byte("a"), MaxKey: []byte("f"), Size: 3}},
		[]uint64{a.ID, b.ID},
	)
	if err != nil {
		t.Fatalf("commit: %v", err)
	}
	if len(merged) != 1 || merged[0].ID != 4 {
		t.Fatalf("unexpected merged: %+v", merged)
	}
	active, _ := d.ActiveSegments()
	if len(active) != 2 || active[0].ID != merged[0].ID || active[1].ID != c.ID {
		t.Fatalf("post-commit active set wrong: %+v", active)
	}

	// A new range touching the surviving segment c must still be rejected.
	if _, err := d.Commit(
		[]NewSegment{{File: "x", MinKey: []byte("e"), MaxKey: []byte("h")}},
		[]uint64{merged[0].ID},
	); err != ErrOverlap {
		t.Fatalf("want overlap with c, got %v", err)
	}

	// Removing an unknown id must fail atomically.
	if _, err := d.Commit(
		[]NewSegment{{File: "y", MinKey: []byte("j"), MaxKey: []byte("k")}},
		[]uint64{9999},
	); err != ErrNotFound {
		t.Fatalf("want ErrNotFound, got %v", err)
	}
	active, _ = d.ActiveSegments()
	if len(active) != 2 {
		t.Fatalf("failed commit mutated state: %d active", len(active))
	}
}

func TestSnapshotPinning(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	d, err := Open(dir, Config{SyncAlways: true})
	if err != nil {
		t.Fatal(err)
	}
	defer d.Close()

	s, _ := d.Register(NewSegment{File: "a", MinKey: []byte("a"), MaxKey: []byte("z")})
	if err := d.WriteSegmentFile("a", []byte("payload")); err != nil {
		t.Fatal(err)
	}
	snap, err := d.Snapshot()
	if err != nil {
		t.Fatal(err)
	}
	segs := snap.Segments()
	if len(segs) != 1 || segs[0].ID != s.ID {
		t.Fatalf("snapshot contents: %+v", segs)
	}

	if _, err := d.Commit(
		[]NewSegment{{File: "b", MinKey: []byte("a"), MaxKey: []byte("z")}},
		[]uint64{s.ID},
	); err != nil {
		t.Fatal(err)
	}

	// Old segment file must survive while the snapshot is live.
	if _, err := os.Stat(filepath.Join(dir, "a")); err != nil {
		t.Fatalf("pinned segment reclaimed: %v", err)
	}
	st := d.Stats()
	if st.ObsoleteSegments != 1 {
		t.Fatalf("want 1 obsolete, got %d", st.ObsoleteSegments)
	}

	snap.Release()
	d.waitForReclaim()
	if _, err := os.Stat(filepath.Join(dir, "a")); !os.IsNotExist(err) {
		t.Fatalf("segment not reclaimed after release: %v", err)
	}
	snap.Release() // idempotent
}
