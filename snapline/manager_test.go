package snapline_test

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"testing"
	"time"

	"prescreen.local/ps-a8c0299b87/snapline"
)

func newTestManager(t *testing.T, opts ...snapline.Option) (*snapline.Manager, string) {
	t.Helper()
	root := filepath.Join(t.TempDir(), "store")
	m, err := snapline.Open(root, opts...)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = m.Close() })
	return m, root
}

func writeSegmentData(t *testing.T, path string, payload string) {
	t.Helper()
	if err := os.WriteFile(path, []byte(payload), 0o644); err != nil {
		t.Fatalf("write segment payload: %v", err)
	}
}

func assertFileExists(t *testing.T, path string) {
	t.Helper()
	if _, err := os.Stat(path); err != nil {
		t.Fatalf("expected file %s to exist: %v", path, err)
	}
}

func assertFileAbsent(t *testing.T, path string) {
	t.Helper()
	if _, err := os.Stat(path); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("expected file %s to be gone, got err=%v", path, err)
	}
}

func segmentFile(root string, id snapline.SegmentID) string {
	return filepath.Join(root, "segments", string(id)+".seg")
}

func snapshotFile(root string, id snapline.SnapshotID) string {
	return filepath.Join(root, "snapshots", string(id)+".json")
}

func createSegments(t *testing.T, m *snapline.Manager, n int) []snapline.SegmentID {
	t.Helper()
	ids := make([]snapline.SegmentID, n)
	for i := range ids {
		id, path, err := m.NewSegment()
		if err != nil {
			t.Fatalf("NewSegment: %v", err)
		}
		writeSegmentData(t, path, fmt.Sprintf("payload-%d", i))
		ids[i] = id
	}
	return ids
}

func unpinAll(t *testing.T, m *snapline.Manager, ids []snapline.SegmentID) {
	t.Helper()
	for _, id := range ids {
		if err := m.Unpin(id); err != nil {
			t.Fatalf("Unpin(%q): %v", id, err)
		}
	}
}

func TestManagerSnapshotProtectAndCascade(t *testing.T) {
	m, root := newTestManager(t)
	segs := createSegments(t, m, 4) // s0..s3, each pinned at creation
	unpinAll(t, m, segs)

	if err := m.CreateSnapshot("root", "", segs[:1]); err != nil {
		t.Fatal(err)
	}
	if err := m.CreateSnapshot("clone1", "root", segs[:2]); err != nil {
		t.Fatal(err)
	}
	if err := m.CreateSnapshot("clone2", "clone1", segs[:3]); err != nil {
		t.Fatal(err)
	}

	for _, id := range segs[:3] {
		if !m.Graph().IsProtected(id) {
			t.Fatalf("segment %q should be protected", id)
		}
		assertFileExists(t, segmentFile(root, id))
	}
	assertFileExists(t, snapshotFile(root, "clone2"))

	// GC must not touch referenced segments or the unreferenced-but... s3
	// is orphan now (created, never snapshotted, unpinned): GC reclaims it.
	gc, err := m.GC()
	if err != nil {
		t.Fatalf("GC: %v", err)
	}
	if fmt.Sprint(gc.Segments) != fmt.Sprint([]snapline.SegmentID{segs[3]}) {
		t.Fatalf("GC removed %v, want only %v", gc.Segments, segs[3])
	}
	assertFileAbsent(t, segmentFile(root, segs[3]))
	for _, id := range segs[:3] {
		assertFileExists(t, segmentFile(root, id))
	}

	// Release root and clone1 while clone2 stays alive: shared base
	// segments must survive.
	if _, err := m.Release("root"); err != nil {
		t.Fatal(err)
	}
	assertFileAbsent(t, snapshotFile(root, "root"))
	if _, err := m.Release("clone1"); err != nil {
		t.Fatal(err)
	}
	for _, id := range segs[:3] {
		assertFileExists(t, segmentFile(root, id))
	}

	// Releasing the final clone cascades every remaining segment away.
	gc, err = m.Release("clone2")
	if err != nil {
		t.Fatal(err)
	}
	sort.Slice(gc.Segments, func(i, j int) bool { return gc.Segments[i] < gc.Segments[j] })
	want := append([]snapline.SegmentID(nil), segs[:3]...)
	sort.Slice(want, func(i, j int) bool { return want[i] < want[j] })
	if fmt.Sprint(gc.Segments) != fmt.Sprint(want) {
		t.Fatalf("cascade GC = %v, want %v", gc.Segments, want)
	}
	for _, id := range segs[:3] {
		assertFileAbsent(t, segmentFile(root, id))
	}
	if len(m.Graph().Segments()) != 0 {
		t.Fatalf("graph still tracks segments: %v", m.Graph().Segments())
	}
}

func TestManagerPinProtectsInflightSegment(t *testing.T) {
	m, root := newTestManager(t)
	id, path, err := m.NewSegment()
	if err != nil {
		t.Fatal(err)
	}
	writeSegmentData(t, path, "inflight")

	// No snapshot references the segment, but the creation pin must keep
	// GC away from it.
	gc, err := m.GC()
	if err != nil {
		t.Fatal(err)
	}
	if len(gc.Segments) != 0 {
		t.Fatalf("GC deleted pinned segment: %v", gc.Segments)
	}
	assertFileExists(t, segmentFile(root, id))
	if count, _ := m.PinCount(id); count != 1 {
		t.Fatalf("PinCount = %d, want 1", count)
	}

	if err := m.Unpin(id); err != nil {
		t.Fatal(err)
	}
	gc, err = m.GC()
	if err != nil {
		t.Fatal(err)
	}
	if len(gc.Segments) != 1 || gc.Segments[0] != id {
		t.Fatalf("GC after unpin = %v, want %v", gc.Segments, id)
	}
	assertFileAbsent(t, segmentFile(root, id))
	if err := m.Unpin(id); err == nil {
		t.Fatal("Unpin without a pin must fail")
	}
}

func TestManagerValidation(t *testing.T) {
	m, _ := newTestManager(t)
	id, path, err := m.NewSegment()
	if err != nil {
		t.Fatal(err)
	}
	_ = path
	if err := m.Unpin(id); err != nil {
		t.Fatal(err)
	}
	bad := snapline.SegmentID("../escape")
	if err := m.CreateSnapshot("ok", "", []snapline.SegmentID{id}); err != nil {
		t.Fatal(err)
	}
	if err := m.CreateSnapshot("evil", "ok", []snapline.SegmentID{bad}); err == nil {
		t.Fatal("manifest with invalid segment id must be rejected")
	}
	if err := m.CreateSnapshot("bad/id", "", []snapline.SegmentID{id}); err == nil {
		t.Fatal("invalid snapshot id must be rejected")
	}
	if _, err := m.SegmentPath(bad); err == nil {
		t.Fatal("invalid segment id on SegmentPath must be rejected")
	}
}

func TestManagerReaper(t *testing.T) {
	root := filepath.Join(t.TempDir(), "store")
	m, err := snapline.Open(root, snapline.WithReaper(20*time.Millisecond))
	if err != nil {
		t.Fatal(err)
	}
	id, path, err := m.NewSegment()
	if err != nil {
		t.Fatal(err)
	}
	writeSegmentData(t, path, "x")
	if err := m.Unpin(id); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if _, err := os.Stat(segmentFile(root, id)); errors.Is(err, os.ErrNotExist) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	assertFileAbsent(t, segmentFile(root, id))
	if err := m.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	if err := m.Close(); !errors.Is(err, snapline.ErrClosed) {
		t.Fatalf("double Close error = %v, want ErrClosed", err)
	}
}
