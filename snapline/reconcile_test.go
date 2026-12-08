package snapline_test

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"testing"

	"prescreen.local/ps-a8c0299b87/snapline"
)

func TestReconcileSweepsCrashOrphansAndTempFiles(t *testing.T) {
	root := filepath.Join(t.TempDir(), "store")
	m, err := snapline.Open(root)
	if err != nil {
		t.Fatal(err)
	}

	// One committed snapshot chain with two segments.
	segs := createSegments(t, m, 2)
	unpinAll(t, m, segs)
	if err := m.CreateSnapshot("root", "", segs[:1]); err != nil {
		t.Fatal(err)
	}
	if err := m.CreateSnapshot("clone", "root", segs); err != nil {
		t.Fatal(err)
	}

	// Simulate a crash mid-write: an orphan segment file nobody
	// references, plus stale temp files in both directories.
	orphanPath := filepath.Join(root, "segments", "orphan-1.seg")
	if err := os.WriteFile(orphanPath, []byte("leak"), 0o644); err != nil {
		t.Fatal(err)
	}
	tmpSeg := filepath.Join(root, "segments", ".seg-x.tmp")
	tmpSnap := filepath.Join(root, "snapshots", ".snap-y.json.tmp")
	for _, p := range []string{tmpSeg, tmpSnap} {
		if err := os.WriteFile(p, []byte("partial"), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}

	// Reopen: reconciliation must sweep the junk and reattach both
	// manifests as live snapshots with full protection.
	m2, err := snapline.Open(root)
	if err != nil {
		t.Fatal(err)
	}
	report, err := m2.LastReconcile()
	if err != nil {
		t.Fatal(err)
	}
	if !report.Healthy() {
		t.Fatalf("reconcile not healthy: %s", report.String())
	}
	if fmt.Sprint(report.OrphanedSegments) != "[orphan-1]" {
		t.Fatalf("orphans = %v", report.OrphanedSegments)
	}
	if fmt.Sprint(report.SweptSegments) != "[orphan-1]" {
		t.Fatalf("swept = %v", report.SweptSegments)
	}
	if len(report.TempFiles) != 2 || len(report.ExtraManifests) != 2 {
		t.Fatalf("temp=%d extra=%d report=%s", len(report.TempFiles), len(report.ExtraManifests), report.String())
	}
	assertFileAbsent(t, orphanPath)
	assertFileAbsent(t, tmpSeg)
	assertFileAbsent(t, tmpSnap)

	if alive, err := m2.Graph().SnapshotAlive("clone"); err != nil || !alive {
		t.Fatalf("clone alive=%v err=%v", alive, err)
	}
	for _, id := range segs {
		if !m2.Graph().IsProtected(id) {
			t.Fatalf("segment %q lost protection after reopen", id)
		}
		assertFileExists(t, segmentFile(root, id))
	}

	// Reattached snapshots remain fully operational: clone can have its
	// own child and releasing everything reclaims all segments.
	newSegs := createSegments(t, m2, 1)
	unpinAll(t, m2, newSegs)
	all := append(append([]snapline.SegmentID{}, segs...), newSegs...)
	if err := m2.CreateSnapshot("clone2", "clone", all); err != nil {
		t.Fatal(err)
	}
	if _, err := m2.Release("root"); err != nil {
		t.Fatal(err)
	}
	if _, err := m2.Release("clone"); err != nil {
		t.Fatal(err)
	}
	if _, err := m2.Release("clone2"); err != nil {
		t.Fatal(err)
	}
	for _, id := range all {
		assertFileAbsent(t, segmentFile(root, id))
	}
}

func TestReconcileReportOnlyKeepsFiles(t *testing.T) {
	root := filepath.Join(t.TempDir(), "store")
	m, err := snapline.Open(root, snapline.WithReconcileReportOnly())
	if err != nil {
		t.Fatal(err)
	}
	orphanPath := filepath.Join(root, "segments", "leak.seg")
	if err := os.WriteFile(orphanPath, []byte("x"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}

	m2, err := snapline.Open(root, snapline.WithReconcileReportOnly())
	if err != nil {
		t.Fatal(err)
	}
	report, err := m2.LastReconcile()
	if err != nil {
		t.Fatal(err)
	}
	if len(report.OrphanedSegments) != 1 || len(report.SweptSegments) != 0 {
		t.Fatalf("report-only sweep unexpected: %s", report.String())
	}
	assertFileExists(t, orphanPath)

	// An explicit sweep reconciliation then removes it.
	report, err = m2.Reconcile(true)
	if err != nil {
		t.Fatal(err)
	}
	if len(report.SweptSegments) != 1 {
		t.Fatalf("explicit sweep = %s", report.String())
	}
	assertFileAbsent(t, orphanPath)
}

func TestReconcileDetectsMissingAndCorrupt(t *testing.T) {
	root := filepath.Join(t.TempDir(), "store")
	m, err := snapline.Open(root)
	if err != nil {
		t.Fatal(err)
	}
	segs := createSegments(t, m, 2)
	unpinAll(t, m, segs)
	if err := m.CreateSnapshot("root", "", segs); err != nil {
		t.Fatal(err)
	}
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}

	// Damage the directory: delete a backing file and corrupt a manifest.
	if err := os.Remove(segmentFile(root, segs[0])); err != nil {
		t.Fatal(err)
	}
	// Semantically corrupt manifest: parseable JSON with salvageable
	// segment references, but an unsupported version so strict loading
	// rejects it.
	corrupt := snapshotFile(root, "root")
	payload := fmt.Sprintf(
		`{"version":99,"id":"root","segments":[%q,%q]}`,
		string(segs[0]), string(segs[1]),
	)
	if err := os.WriteFile(corrupt, []byte(payload), 0o644); err != nil {
		t.Fatal(err)
	}

	m2, err := snapline.Open(root)
	if err != nil {
		t.Fatal(err)
	}
	report, err := m2.LastReconcile()
	if err != nil {
		t.Fatal(err)
	}
	if report.Healthy() {
		t.Fatal("damaged store must not report healthy")
	}
	if len(report.MissingSegments) != 1 || report.MissingSegments[0] != segs[0] {
		t.Fatalf("missing = %v", report.MissingSegments)
	}
	if len(report.CorruptManifests) != 1 {
		t.Fatalf("corrupt = %v", report.CorruptManifests)
	}
}

func TestReopenIdempotentAndEmptyStore(t *testing.T) {
	root := filepath.Join(t.TempDir(), "store")
	for range 3 {
		m, err := snapline.Open(root)
		if err != nil {
			t.Fatal(err)
		}
		report, err := m.LastReconcile()
		if err != nil {
			t.Fatal(err)
		}
		if !report.Healthy() {
			t.Fatalf("empty store unhealthy: %s", report.String())
		}
		if err := m.Close(); err != nil {
			t.Fatal(err)
		}
	}

	// GC on a manager with nothing tracked is a safe no-op.
	m, err := snapline.Open(root)
	if err != nil {
		t.Fatal(err)
	}
	gc, err := m.GC()
	if err != nil {
		t.Fatal(err)
	}
	if len(gc.Segments) != 0 || len(gc.Missing) != 0 {
		t.Fatalf("empty GC = %+v", gc)
	}
	if _, err := m.LastReconcile(); err != nil {
		t.Fatalf("LastReconcile: %v", err)
	}
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := m.GC(); !errors.Is(err, snapline.ErrClosed) {
		t.Fatalf("GC after close error = %v, want ErrClosed", err)
	}
}

func TestReconcileStaleManifestAfterRelease(t *testing.T) {
	root := filepath.Join(t.TempDir(), "store")
	m, err := snapline.Open(root)
	if err != nil {
		t.Fatal(err)
	}
	segs := createSegments(t, m, 1)
	unpinAll(t, m, segs)
	if err := m.CreateSnapshot("root", "", segs); err != nil {
		t.Fatal(err)
	}
	if _, err := m.Release("root"); err != nil {
		t.Fatal(err)
	}
	// Both the manifest and the segment file must be gone after a full
	// cascade. Re-create a stale manifest as if a crash had left the unlink
	// undone.
	stale := snapshotFile(root, "root")
	payload := fmt.Sprintf(`{"version":1,"id":"root","segments":[%q]}`, string(segs[0]))
	if err := os.WriteFile(stale, []byte(payload), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := m.Close(); err != nil {
		t.Fatal(err)
	}

	m2, err := snapline.Open(root)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := m2.Graph().SnapshotAlive("root"); !errors.Is(err, snapline.ErrSnapshotNotFound) {
		t.Fatalf("stale manifest SnapshotAlive err = %v, want ErrSnapshotNotFound", err)
	}
	// The stale manifest is flagged as dangling and its missing backing
	// segment is surfaced rather than silently ignored.
	report, err := m2.LastReconcile()
	if err != nil {
		t.Fatal(err)
	}
	if len(report.DanglingManifests) != 1 || report.DanglingManifests[0] != "root" {
		t.Fatalf("DanglingManifests = %v, want [root]", report.DanglingManifests)
	}
	if len(report.MissingSegments) != 1 {
		t.Fatalf("MissingSegments = %v, want the stale segment", report.MissingSegments)
	}
}
