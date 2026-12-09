package sweep

import (
	"context"
	"path/filepath"
	"testing"

	"prescreen.local/ps-28ebbc6b6b/cleanuplog"
)

type fakeReclaimer struct {
	calls   int
	items   [][]cleanuplog.Item
	updated map[string]Layer
}

func (r *fakeReclaimer) ReclaimItems(_ context.Context, items []cleanuplog.Item) (map[string]Layer, error) {
	r.calls++
	r.items = append(r.items, append([]cleanuplog.Item(nil), items...))
	return r.updated, nil
}

func TestManifestApplyReclaimAndFences(t *testing.T) {
	manifest := NewManifest()
	manifest.Layers = []Layer{{ID: "L0-1", Path: "L0-1.seg", RecordCount: 3, Size: 100}}
	manifest.Entries = map[string][]Ref{
		"k": {
			{Key: "k", Version: 1, Layer: "L0-1"},
			{Key: "k", Version: 2, Layer: "L0-1"},
			{Key: "k", Version: 3, Layer: "L0-1"},
		},
	}
	items := []cleanuplog.Item{{Key: "k", Version: 1}, {Key: "k", Version: 2}}
	updated := map[string]Layer{"L0-1": {ID: "L0-1", Path: "L0-1.seg", RecordCount: 1, Size: 40}}

	manifest.ApplyReclaim(items, updated, 7)
	if !manifest.HasBatch(7) || manifest.CleanupSeq != 7 || manifest.Revision != 1 {
		t.Fatalf("manifest state wrong: %+v", manifest)
	}
	refs := manifest.Entries["k"]
	if len(refs) != 1 || refs[0].Version != 3 {
		t.Fatalf("exact versions not removed: %+v", refs)
	}
	if manifest.Layers[0].RecordCount != 1 || manifest.Layers[0].Size != 40 {
		t.Fatalf("layer update not merged: %+v", manifest.Layers[0])
	}

	fence := BuildFences([]cleanuplog.Record{{
		Seq: 7, Kind: cleanuplog.KindBatch, Items: items,
	}})
	if seq, ok := fence.Reaped("k", 2); !ok || seq != 7 {
		t.Fatalf("fence wrong: %+v", fence)
	}
	if _, ok := fence.Reaped("k", 3); ok {
		t.Fatal("surviving version fenced")
	}
}

func TestCoordinatorReconcilesLogAheadAndCompletes(t *testing.T) {
	dir := t.TempDir()
	logPath := filepath.Join(dir, "cleanup.log")
	log, err := cleanuplog.Open(logPath)
	if err != nil {
		t.Fatal(err)
	}
	items := []cleanuplog.Item{{Key: "k", Version: 1}, {Key: "k", Version: 2}}
	batch, err := log.Append(cleanuplog.Record{Kind: cleanuplog.KindBatch, Items: items})
	if err != nil {
		t.Fatal(err)
	}
	if err := log.Close(); err != nil {
		t.Fatal(err)
	}

	coordinator, records, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 1 || records[0].Seq != batch.Seq {
		t.Fatalf("unexpected recovered records: %+v", records)
	}

	manifest := NewManifest()
	manifest.Layers = []Layer{{ID: "L0-1", Path: "L0-1.seg", RecordCount: 2, Size: 80}}
	manifest.Entries = map[string][]Ref{
		"k": {
			{Key: "k", Version: 1, Layer: "L0-1"},
			{Key: "k", Version: 2, Layer: "L0-1"},
		},
	}
	reclaimer := &fakeReclaimer{updated: map[string]Layer{
		"L0-1": {ID: "L0-1", Path: "L0-1.seg", RecordCount: 0, Size: 0},
	}}

	fence, err := coordinator.Reconcile(context.Background(), manifest, reclaimer)
	if err != nil {
		t.Fatal(err)
	}
	if len(reclaimer.items) != 1 || len(reclaimer.items[0]) != 2 {
		t.Fatalf("reclaimer calls=%+v", reclaimer.items)
	}
	if _, ok := fence.Reaped("k", 1); !ok {
		t.Fatal("fence missing")
	}
	if !manifest.HasBatch(batch.Seq) || manifest.CleanupSeq != batch.Seq {
		t.Fatalf("manifest not reconciled: %+v", manifest)
	}
	if len(manifest.Entries) != 0 {
		t.Fatalf("manifest entries remain: %+v", manifest.Entries)
	}

	records, err = coordinator.Log().ReadAll()
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 2 || records[1].Kind != cleanuplog.KindCompleted || records[1].BatchSeq != batch.Seq {
		t.Fatalf("completion missing: %+v", records)
	}

	// A second recovery pass is idempotent and does not append another completion.
	if _, err := coordinator.Reconcile(context.Background(), manifest, reclaimer); err != nil {
		t.Fatal(err)
	}
	records, _ = coordinator.Log().ReadAll()
	if len(records) != 2 || reclaimer.calls != 2 {
		t.Fatalf("reconcile not idempotent: records=%d reclaimCalls=%d", len(records), reclaimer.calls)
	}

	newItems := []cleanuplog.Item{{Key: "k", Version: 3}}
	committed, err := coordinator.Commit(context.Background(), newItems, manifest, reclaimer)
	if err != nil {
		t.Fatal(err)
	}
	if committed.Seq != 3 {
		t.Fatalf("new batch seq=%d", committed.Seq)
	}
	records, _ = coordinator.Log().ReadAll()
	if len(records) != 4 {
		t.Fatalf("commit did not append batch+completion: %+v", records)
	}
	if !manifest.HasBatch(3) || manifest.CleanupSeq != 3 {
		t.Fatalf("commit manifest wrong: %+v", manifest)
	}
}
