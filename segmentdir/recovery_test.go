package segmentdir

import (
	"os"
	"path/filepath"
	"testing"
)

func reopen(t *testing.T, dir string, cfg Config) *Directory {
	t.Helper()
	d, err := Open(dir, cfg)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	t.Cleanup(func() { d.Close() })
	return d
}

func activeIDs(t *testing.T, d *Directory) []uint64 {
	t.Helper()
	segs, err := d.ActiveSegments()
	if err != nil {
		t.Fatal(err)
	}
	ids := make([]uint64, len(segs))
	for i, s := range segs {
		ids[i] = s.ID
	}
	return ids
}

func TestRecoveryAfterRestart(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	cfg := Config{SyncAlways: true}
	d, _ := Open(dir, cfg)
	a, _ := d.Register(NewSegment{File: "a", MinKey: []byte("a"), MaxKey: []byte("c")})
	b, _ := d.Register(NewSegment{File: "b", MinKey: []byte("d"), MaxKey: []byte("f")})
	os.WriteFile(filepath.Join(dir, "a"), []byte("x"), 0o600)
	os.WriteFile(filepath.Join(dir, "b"), []byte("x"), 0o600)
	os.WriteFile(filepath.Join(dir, "m"), []byte("x"), 0o600)
	m, _ := d.Commit(
		[]NewSegment{{File: "m", MinKey: []byte("a"), MaxKey: []byte("f")}},
		[]uint64{a.ID, b.ID},
	)
	d.Close()

	d2 := reopen(t, dir, cfg)
	ids := activeIDs(t, d2)
	if len(ids) != 1 || ids[0] != m[0].ID {
		t.Fatalf("recovered active set = %v, want [%d]", ids, m[0].ID)
	}
	// Obsolete segment files are scheduled for reclaim on open.
	d2.waitForReclaim()
	for _, name := range []string{"a", "b"} {
		if _, err := os.Stat(filepath.Join(dir, name)); !os.IsNotExist(err) {
			t.Fatalf("orphan %s not swept: %v", name, err)
		}
	}
	if _, err := os.Stat(filepath.Join(dir, "m")); os.IsNotExist(err) {
		t.Fatal("active segment file missing after recovery")
	}
}

func TestTornTailRecovery(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	cfg := Config{SyncAlways: true}
	d, _ := Open(dir, cfg)
	a, _ := d.Register(NewSegment{File: "a", MinKey: []byte("a"), MaxKey: []byte("c")})
	d.Close()

	// Simulate a kill mid-write: append arbitrary partial bytes to the
	// manifest. Open must discard the torn tail and load the intact prefix.
	mp := filepath.Join(dir, manifestName)
	st, _ := os.Stat(mp)
	goodSize := st.Size()
	f, err := os.OpenFile(mp, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write([]byte{0x85, 0xff, 0x02, 0x77, 0x13}); err != nil {
		t.Fatal(err)
	}
	f.Close()

	d2 := reopen(t, dir, cfg)
	ids := activeIDs(t, d2)
	if len(ids) != 1 || ids[0] != a.ID {
		t.Fatalf("recovered = %v, want [%d]", ids, a.ID)
	}
	// Tail truncated to the last good frame.
	st2, _ := os.Stat(mp)
	if st2.Size() != goodSize {
		t.Fatalf("manifest size %d, want repaired %d", st2.Size(), goodSize)
	}
	// Directory remains fully writable after repair.
	if _, err := d2.Register(NewSegment{File: "b", MinKey: []byte("d"), MaxKey: []byte("f")}); err != nil {
		t.Fatalf("write after repair: %v", err)
	}
}

func TestCheckpointCompact(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	cfg := Config{SyncAlways: true}
	d, _ := Open(dir, cfg)
	a, _ := d.Register(NewSegment{File: "a", MinKey: []byte("a"), MaxKey: []byte("c")})
	b, _ := d.Register(NewSegment{File: "b", MinKey: []byte("d"), MaxKey: []byte("f")})
	d.Commit(
		[]NewSegment{{File: "m", MinKey: []byte("a"), MaxKey: []byte("f")}},
		[]uint64{a.ID, b.ID},
	)
	if err := d.Checkpoint(); err != nil {
		t.Fatalf("checkpoint: %v", err)
	}
	// More writes after checkpoint must continue to append correctly.
	c, err := d.Register(NewSegment{File: "c", MinKey: []byte("g"), MaxKey: []byte("j")})
	if err != nil {
		t.Fatalf("post-checkpoint register: %v", err)
	}
	d.Close()

	d2 := reopen(t, dir, cfg)
	ids := activeIDs(t, d2)
	if len(ids) != 2 {
		t.Fatalf("want 2 active after checkpoint recovery, got %v", ids)
	}
	found := map[uint64]bool{}
	for _, id := range ids {
		found[id] = true
	}
	if !found[c.ID] {
		t.Fatalf("post-checkpoint segment %d missing in %v", c.ID, ids)
	}
}

func TestOrphanSweepNoReclaim(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	cfg := Config{SyncAlways: true, NoReclaim: true}
	d, _ := Open(dir, cfg)
	a, _ := d.Register(NewSegment{File: "a", MinKey: []byte("a"), MaxKey: []byte("c")})
	os.WriteFile(filepath.Join(dir, "a"), []byte("x"), 0o600)
	d.Commit(
		[]NewSegment{{File: "m", MinKey: []byte("a"), MaxKey: []byte("c")}},
		[]uint64{a.ID},
	)
	d.Close()

	d2 := reopen(t, dir, cfg)
	d2.waitForReclaim()
	// NoReclaim keeps the file on disk but the segment stays out of the
	// active set and out of the directory's bookkeeping.
	if _, err := os.Stat(filepath.Join(dir, "a")); err != nil {
		t.Fatalf("NoReclaim removed file: %v", err)
	}
	if ids := activeIDs(t, d2); len(ids) != 1 || ids[0] == a.ID {
		t.Fatalf("obsolete segment leaked into active set: %v", ids)
	}
}
