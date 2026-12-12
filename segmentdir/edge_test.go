package segmentdir

import (
	"path/filepath"
	"testing"
)

func TestEmptyDirReopen(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	d, err := Open(dir, Config{SyncAlways: true})
	if err != nil {
		t.Fatal(err)
	}
	if err := d.Close(); err != nil {
		t.Fatal(err)
	}
	d2, err := Open(dir, Config{})
	if err != nil {
		t.Fatalf("reopen empty: %v", err)
	}
	segs, err := d2.ActiveSegments()
	if err != nil {
		t.Fatal(err)
	}
	if len(segs) != 0 {
		t.Fatalf("empty dir has %d segments", len(segs))
	}
	if err := d2.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestDoubleCloseAndOpsAfterClose(t *testing.T) {
	d := newTestDir(t, Config{})
	if _, err := d.Register(NewSegment{File: "a", MinKey: []byte("k"), MaxKey: []byte("k")}); err != nil {
		t.Fatal(err)
	}
	if err := d.Close(); err != nil {
		t.Fatal(err)
	}
	if err := d.Close(); err != nil {
		t.Fatalf("second close: %v", err)
	}
	if _, err := d.Snapshot(); err != ErrClosed {
		t.Fatalf("snapshot after close: %v", err)
	}
	if _, err := d.Register(NewSegment{File: "x", MinKey: []byte("a"), MaxKey: []byte("b")}); err != ErrClosed {
		t.Fatalf("register after close: %v", err)
	}
	if _, err := d.ActiveSegments(); err != ErrClosed {
		t.Fatalf("active after close: %v", err)
	}
	if err := d.Checkpoint(); err != ErrClosed {
		t.Fatalf("checkpoint after close: %v", err)
	}
}

func TestCommitMultipleAddsDisjoint(t *testing.T) {
	d := newTestDir(t, Config{SyncAlways: true})
	added, err := d.Commit([]NewSegment{
		{File: "a", MinKey: []byte("a"), MaxKey: []byte("c")},
		{File: "b", MinKey: []byte("d"), MaxKey: []byte("f")},
		{File: "c", MinKey: []byte("g"), MaxKey: []byte("i")},
	}, nil)
	if err != nil {
		t.Fatal(err)
	}
	if len(added) != 3 {
		t.Fatalf("want 3 added, got %d", len(added))
	}
	// Two added ranges overlapping each other must be rejected atomically.
	if _, err := d.Commit([]NewSegment{
		{File: "x", MinKey: []byte("j"), MaxKey: []byte("l")},
		{File: "y", MinKey: []byte("k"), MaxKey: []byte("m")},
	}, nil); err != ErrOverlap {
		t.Fatalf("self-overlap commit: %v", err)
	}
	segs, _ := d.ActiveSegments()
	if len(segs) != 3 {
		t.Fatalf("failed batch mutated state: %d", len(segs))
	}
}

func TestRemovalOnlyCommit(t *testing.T) {
	d := newTestDir(t, Config{SyncAlways: true})
	s, _ := d.Register(NewSegment{File: "a", MinKey: []byte("a"), MaxKey: []byte("c")})
	if _, err := d.Commit(nil, []uint64{s.ID}); err != nil {
		t.Fatalf("removal-only commit: %v", err)
	}
	segs, _ := d.ActiveSegments()
	if len(segs) != 0 {
		t.Fatalf("want empty active set, got %d", len(segs))
	}
}
