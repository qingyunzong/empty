package flipcommit_test

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"prescreen.local/ps-5ccd1f8de7/flipcommit"
)

func TestCleanMergeAndRestart(t *testing.T) {
	root := t.TempDir()
	engine := openEngine(t, root, nil)

	seedResult := mustMerge(t, engine, buildRequest(nil, seedShards(), nil))
	if seedResult.Version != 1 {
		t.Fatalf("seed version = %d, want 1", seedResult.Version)
	}
	wantSeedHist := bucketVec(map[int]uint64{0: 100, 1: 10, 2: 200, 3: 20, 4: 300, 5: 30})
	if !reflect.DeepEqual(seedResult.Histogram.Buckets, wantSeedHist) {
		t.Fatalf("seed histogram = %v, want %v", seedResult.Histogram.Buckets, wantSeedHist)
	}

	merged := mustMerge(t, engine, buildRequest(canonicalRetire(), canonicalNewShards(), nil))
	if merged.Version != 2 {
		t.Fatalf("merge version = %d, want 2", merged.Version)
	}
	wantMergedHist := bucketVec(map[int]uint64{0: 110, 2: 210, 4: 610, 5: 30, 6: 40})
	if !reflect.DeepEqual(merged.Histogram.Buckets, wantMergedHist) {
		t.Fatalf("merged histogram = %v, want %v", merged.Histogram.Buckets, wantMergedHist)
	}

	records, err := engine.LogRecords()
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 2 {
		t.Fatalf("log records = %d, want 2", len(records))
	}
	wantDelta := []int64{10, -10, 10, -20, 310, 0, 40, 0}
	if !reflect.DeepEqual(records[1].HistDelta, wantDelta) {
		t.Fatalf("unexpected incremental delta = %v, want %v", records[1].HistDelta, wantDelta)
	}

	verify, err := engine.Verify(context.Background())
	if err != nil || !verify.OK {
		t.Fatalf("verify failed: err=%v report=%+v", err, verify)
	}
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}

	// Restart: Open must replay and reconcile to the same state.
	reopened := openEngine(t, root, nil)
	if got := reopened.CurrentManifest(); !reflect.DeepEqual(got.Shards, merged.Manifest.Shards) {
		t.Fatalf("post-restart manifest mismatch:\n got %+v\nwant %+v", got.Shards, merged.Manifest.Shards)
	}
	if got := reopened.Histogram(); !reflect.DeepEqual(got.Buckets, wantMergedHist) || got.Version != 2 {
		t.Fatalf("post-restart histogram = %+v, want version 2 %v", got, wantMergedHist)
	}
	report, err := reopened.Reconcile(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if report.ReplayedCommits != 2 || report.FinalVersion != 2 {
		t.Fatalf("unexpected reconcile report: %+v", report)
	}
	verify, err = reopened.Verify(context.Background())
	if err != nil || !verify.OK {
		t.Fatalf("post-restart verify failed: err=%v report=%+v", err, verify)
	}
}

func TestOrphanCleanupSweepsHalfProducts(t *testing.T) {
	root := t.TempDir()
	engine := openEngine(t, root, nil)
	mustMerge(t, engine, buildRequest(nil, seedShards(), nil))

	orphans := map[string][]byte{
		filepath.Join("staging", "txn-deadbeef", "half-shard.sst"):       []byte("half"),
		filepath.Join("hist", ".HISTOGRAM.tmp-123456"):                   []byte("{partial"),
		filepath.Join("manifests", ".MANIFEST.tmp-654321"):               []byte("{partial"),
		filepath.Join("manifests", "manifest-00000000000000000099.json"): []byte("{}"),
		filepath.Join("tables", "orphan-old-table.sst"):                  []byte("old"),
	}
	for rel, content := range orphans {
		path := filepath.Join(root, rel)
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, content, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	deadDir := filepath.Join(root, "staging", "txn-deadbeef")
	if err := os.MkdirAll(deadDir, 0o755); err != nil {
		t.Fatal(err)
	}

	report, err := engine.Cleanup(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if len(report.RemovedStagingDirs) != 1 {
		t.Fatalf("staging removals = %v", report.RemovedStagingDirs)
	}
	if len(report.RemovedTempFiles) != 2 {
		t.Fatalf("temp removals = %v", report.RemovedTempFiles)
	}
	if len(report.RemovedOrphanManifests) != 1 {
		t.Fatalf("manifest removals = %v", report.RemovedOrphanManifests)
	}
	if len(report.RemovedOrphanTables) != 1 {
		t.Fatalf("table removals = %v", report.RemovedOrphanTables)
	}

	for rel := range orphans {
		if _, err := os.Stat(filepath.Join(root, rel)); !os.IsNotExist(err) {
			t.Fatalf("orphan %s still present (stat err=%v)", rel, err)
		}
	}
	verify, err := engine.Verify(context.Background())
	if err != nil || !verify.OK {
		t.Fatalf("verify after cleanup: err=%v report=%+v", err, verify)
	}
}

func TestOrphanQuarantineMovesInsteadOfDeletes(t *testing.T) {
	root := t.TempDir()
	engine, err := flipcommit.Open(root, flipcommit.Config{
		BucketCount: testBuckets,
		Quarantine:  true,
	})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = engine.Close() })
	mustMerge(t, engine, buildRequest(nil, seedShards(), nil))

	orphan := filepath.Join(root, "tables", "lost-shard.sst")
	if err := os.WriteFile(orphan, []byte("lost"), 0o644); err != nil {
		t.Fatal(err)
	}
	report, err := engine.Cleanup(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	if len(report.Quarantined) != 1 {
		t.Fatalf("quarantine report = %+v", report)
	}
	if _, err := os.Stat(orphan); !os.IsNotExist(err) {
		t.Fatalf("orphan still in tables: %v", err)
	}
	quarantined := filepath.Join(root, report.Quarantined[0])
	content, err := os.ReadFile(quarantined)
	if err != nil {
		t.Fatalf("quarantined file missing: %v", err)
	}
	if string(content) != "lost" {
		t.Fatalf("quarantined content = %q", content)
	}
}

func TestLockContention(t *testing.T) {
	root := t.TempDir()
	first := openEngine(t, root, nil)
	_, err := flipcommit.Open(root, flipcommit.Config{BucketCount: testBuckets})
	if !errors.Is(err, flipcommit.ErrLocked) {
		t.Fatalf("second Open error = %v, want ErrLocked", err)
	}
	if err := first.Close(); err != nil {
		t.Fatal(err)
	}
	second, err := flipcommit.Open(root, flipcommit.Config{BucketCount: testBuckets})
	if err != nil {
		t.Fatalf("reopen after close: %v", err)
	}
	_ = second.Close()
}

func TestInvalidRequests(t *testing.T) {
	root := t.TempDir()
	engine := openEngine(t, root, nil)
	mustMerge(t, engine, buildRequest(nil, seedShards(), nil))

	if _, err := engine.Merge(context.Background(), flipcommit.MergeRequest{}); !errors.Is(err, flipcommit.ErrInvalidRequest) {
		t.Fatalf("nil Build: err=%v", err)
	}
	if _, err := engine.Merge(context.Background(), buildRequest([]string{"tables/nope.sst"}, canonicalNewShards(), nil)); !errors.Is(err, flipcommit.ErrInvalidRequest) {
		t.Fatalf("unknown retire: err=%v", err)
	}
	badCounts := []tcShard{{
		name: "bad.sst", content: "x", minKey: "a", maxKey: "b",
		counts: []uint64{1, 2, 3},
	}}
	if _, err := engine.Merge(context.Background(), buildRequest(nil, badCounts, nil)); !errors.Is(err, flipcommit.ErrInvalidRequest) {
		t.Fatalf("bad counts: err=%v", err)
	}
	duplicateNames := []tcShard{
		{name: "dup.sst", content: "a", minKey: "a", maxKey: "b", counts: bucketVec(nil)},
		{name: "dup.sst", content: "b", minKey: "c", maxKey: "d", counts: bucketVec(nil)},
	}
	if _, err := engine.Merge(context.Background(), buildRequest(nil, duplicateNames, nil)); !errors.Is(err, flipcommit.ErrInvalidRequest) {
		t.Fatalf("duplicate names: err=%v", err)
	}

	// Failed validation must not mutate committed state.
	manifest := engine.CurrentManifest()
	histogram := engine.Histogram()
	verify, err := engine.Verify(context.Background())
	if err != nil || !verify.OK {
		t.Fatalf("state broken after invalid requests: %v %+v", err, verify)
	}
	if engine.CurrentManifest().Version != manifest.Version {
		t.Fatal("manifest version changed after invalid request")
	}
	if !reflect.DeepEqual(engine.Histogram().Buckets, histogram.Buckets) {
		t.Fatal("histogram changed after invalid request")
	}
}

// TestSameEngineReconcileAfterPostCommitFault verifies the in-process
// reconciliation API finishes a committed flip when the fault controller
// is disarmed without restarting the engine.
func TestSameEngineReconcileAfterPostCommitFault(t *testing.T) {
	root := t.TempDir()
	seedRoot(t, root)
	controller := flipcommit.NewFaultController(flipcommit.FaultPlan{
		Cut:  flipcommit.CutPointerFlip,
		Mode: flipcommit.FaultError,
	})
	engine := openEngineNoCleanup(t, root, controller)
	_, err := engine.Merge(context.Background(), buildRequest(canonicalRetire(), canonicalNewShards(), controller))
	if !errors.Is(err, flipcommit.ErrFaultInjected) {
		t.Fatalf("Merge err = %v, want ErrFaultInjected", err)
	}
	controller.Reset()
	report, err := engine.Reconcile(context.Background())
	if err != nil {
		t.Fatalf("Reconcile: %v", err)
	}
	if report.FinalVersion != 2 || report.ReplayedCommits != 2 {
		t.Fatalf("report = %+v", report)
	}
	goldenRoot, goldenManifest, goldenHistogram := goldenState(t, true)
	assertConvergedToGolden(t, root, goldenRoot, engine, 2, goldenManifest, goldenHistogram)
	if err := engine.Close(); err != nil {
		t.Fatal(err)
	}
}
