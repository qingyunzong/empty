package mvccwatermark

import (
	"bytes"
	"path/filepath"
	"testing"
)

func TestLayeredGCProtectsLongSnapshotThenConverges(t *testing.T) {
	landmarkStore, err := NewLandmarkStore(filepath.Join(t.TempDir(), "cleanup.landmark"))
	if err != nil {
		t.Fatal(err)
	}
	registry := NewRegistry()
	store := NewLayeredStore(registry, WithLandmark(landmarkStore))

	oldSeq, err := store.Put("key", []byte("old-value"))
	if err != nil {
		t.Fatal(err)
	}

	longView := store.BeginRead()
	if longView.Seq() <= oldSeq {
		t.Fatalf("long snapshot seq %d does not follow old commit %d", longView.Seq(), oldSeq)
	}

	deleteSeq, err := store.Delete("key")
	if err != nil {
		t.Fatal(err)
	}

	first, err := store.GCOnce()
	if err != nil {
		t.Fatalf("first GC: %v", err)
	}
	if first.RemovedVersions != 0 || first.DroppedTombstones != 0 || first.RetainedTombstones != 1 {
		t.Fatalf("first GC report = %+v", first)
	}
	if first.Watermark != longView.Seq() {
		t.Fatalf("GC watermark = %d, want long view %d", first.Watermark, longView.Seq())
	}

	value, exists, err := store.Get("key", longView)
	if err != nil || !exists || !bytes.Equal(value, []byte("old-value")) {
		t.Fatalf("long view read = %q exists=%v err=%v", value, exists, err)
	}

	shortView := store.BeginRead()
	value, exists, err = store.Get("key", shortView)
	if err != nil || exists || value != nil {
		t.Fatalf("short view after delete = %q exists=%v err=%v", value, exists, err)
	}
	shortView.Release()
	longView.Release()

	second, err := store.GCOnce()
	if err != nil {
		t.Fatalf("second GC: %v", err)
	}
	if second.RemovedVersions != 2 || second.DroppedTombstones != 1 || second.RetainedTombstones != 0 {
		t.Fatalf("second GC report = %+v", second)
	}
	if store.VersionCount() != 0 {
		t.Fatalf("version count after convergence = %d, want 0", store.VersionCount())
	}

	afterCleanup := store.BeginRead()
	defer afterCleanup.Release()
	value, exists, err = store.Get("key", afterCleanup)
	if err != nil || exists || value != nil {
		t.Fatalf("post-GC read = %q exists=%v err=%v", value, exists, err)
	}

	loaded, err := landmarkStore.Load()
	if err != nil {
		t.Fatalf("load landmark: %v", err)
	}
	if loaded.Epoch != second.Landmark.Epoch || loaded.Boundary != second.Landmark.Boundary {
		t.Fatalf("persisted landmark %+v does not match report %+v", loaded, second.Landmark)
	}
	if deleteSeq <= oldSeq {
		t.Fatalf("delete seq %d should be after put seq %d", deleteSeq, oldSeq)
	}
}

func TestCrossLayerSeededTombstoneAndOldValueStayUntilWatermark(t *testing.T) {
	registry := NewRegistry()
	store := NewLayeredStore(registry)

	oldView := registry.Register(Seq(10))
	defer oldView.Release()
	store.SeedVersion(Version{
		Key:   "cross",
		Seq:   10,
		Value: []byte("bottom-old"),
		Layer: 2,
	})
	store.SeedVersion(Version{
		Key:     "cross",
		Seq:     20,
		Deleted: true,
		Layer:   0,
	})

	report, err := store.GCWithWatermark(Seq(10))
	if err != nil {
		t.Fatal(err)
	}
	if report.RemovedVersions != 0 || report.RetainedTombstones != 1 {
		t.Fatalf("safe watermark GC report = %+v", report)
	}

	value, exists, err := store.Get("cross", oldView)
	if err != nil || !exists || string(value) != "bottom-old" {
		t.Fatalf("old long view read = %q exists=%v err=%v", value, exists, err)
	}

	oldView.Release()
	report, err = store.GCOnce()
	if err != nil {
		t.Fatal(err)
	}
	if report.RemovedVersions != 2 || report.DroppedTombstones != 1 {
		t.Fatalf("recovery GC report = %+v", report)
	}
	if store.VersionCount() != 0 {
		t.Fatalf("remaining versions = %d", store.VersionCount())
	}
}

func TestTombstonePolicyDoesNotOverwriteLowerHistoryDecision(t *testing.T) {
	input := TombstoneInput{
		TombstoneSeq:              30,
		Layer:                     0,
		OlderValueRemains:         true,
		AllOlderVersionsReclaimed: false,
		Watermark:                 NoWatermark,
	}
	if verdict := DecideTombstone(input); verdict != TombstoneRetain {
		t.Fatalf("verdict = %s, want retain", verdict)
	}
}

func TestCrashRecoveryLandmarkAndViewCleanup(t *testing.T) {
	path := filepath.Join(t.TempDir(), "crash-cleanup.landmark")
	firstLandmarkStore, err := NewLandmarkStore(path)
	if err != nil {
		t.Fatal(err)
	}

	firstRegistry := NewRegistry()
	firstStore := NewLayeredStore(firstRegistry, WithLandmark(firstLandmarkStore))
	oldSeq, err := firstStore.Put("crash-key", []byte("durable-old"))
	if err != nil {
		t.Fatal(err)
	}
	// The lease is intentionally not released: a crash loses all in-memory
	// registry state just as an abnormal process exit would.
	_ = firstStore.BeginRead()
	deleteSeq, err := firstStore.Delete("crash-key")
	if err != nil {
		t.Fatal(err)
	}
	firstReport, err := firstStore.GCOnce()
	if err != nil {
		t.Fatalf("first GC: %v", err)
	}
	if firstReport.RemovedVersions != 0 || firstReport.RetainedTombstones != 1 {
		t.Fatalf("pre-crash GC report = %+v", firstReport)
	}

	// Simulate process crash: all in-memory stores and leases disappear without
	// calling Release. The checksummed landmark file is the only recovery state.
	firstStore = nil
	firstRegistry = nil
	firstLandmarkStore = nil

	recoveryRegistry := NewRegistry()
	recovery, err := Recover(path, recoveryRegistry)
	if err != nil {
		t.Fatalf("Recover: %v", err)
	}
	if !recovery.Found {
		t.Fatal("expected durable landmark after simulated crash")
	}
	if recovery.Watermark != Seq(2) {
		t.Fatalf("recovery watermark = %d, want persisted conservative bound 2", recovery.Watermark)
	}

	recoveredStore := NewLayeredStore(recoveryRegistry, WithLandmark(recovery.Store))
	recoveredStore.SeedVersion(Version{
		Key:   "crash-key",
		Seq:   oldSeq,
		Value: []byte("durable-old"),
		Layer: 2,
	})
	recoveredStore.SeedVersion(Version{
		Key:     "crash-key",
		Seq:     deleteSeq,
		Deleted: true,
		Layer:   0,
	})

	recoveryReport, err := recoveredStore.GCWithWatermark(recovery.Watermark)
	if err != nil {
		t.Fatalf("recovery conservative GC: %v", err)
	}
	if recoveryReport.RemovedVersions != 0 || recoveryReport.RetainedTombstones != 1 {
		t.Fatalf("recovery GC report = %+v", recoveryReport)
	}

	loaded, err := recovery.Store.Load()
	if err != nil {
		t.Fatalf("load recovery landmark: %v", err)
	}
	if loaded.Epoch != 2 || loaded.Boundary != deleteSeq {
		t.Fatalf("recovery landmark = %+v, want epoch 2 boundary %d", loaded, deleteSeq)
	}

	// The crashed process's in-memory views are dead. A fresh recovery sweep can
	// now reclaim the old value and tombstone through the same policy.
	finalReport, err := recoveredStore.GCOnce()
	if err != nil {
		t.Fatalf("final recovery GC: %v", err)
	}
	if finalReport.RemovedVersions != 2 || finalReport.DroppedTombstones != 1 {
		t.Fatalf("final recovery report = %+v", finalReport)
	}
	if recoveredStore.VersionCount() != 0 {
		t.Fatalf("recovered store versions = %d, want 0", recoveredStore.VersionCount())
	}

	finalLandmark, err := recovery.Store.Load()
	if err != nil {
		t.Fatal(err)
	}
	if finalLandmark.Epoch != 3 || finalLandmark.Watermark != NoWatermark {
		t.Fatalf("final landmark = %+v", finalLandmark)
	}
}
