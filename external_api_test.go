package progress_test

import (
	"testing"
	"time"

	progress "prescreen.local/ps-f9b6926631"
)

func TestImportablePackageWorkflow(t *testing.T) {
	dir := t.TempDir()
	store, err := progress.Open(dir,
		progress.WithSnapshotEvery(10_000),
		progress.WithPeriodicSync(50*time.Millisecond),
	)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}

	if err := store.Report(progress.Range{Start: 1, End: 100}); err != nil {
		t.Fatalf("Report: %v", err)
	}
	if err := store.Add(100, 200); err != nil {
		t.Fatalf("Add: %v", err)
	}
	if got := store.CompletedRanges(); len(got) != 1 || got[0] != (progress.Range{Start: 1, End: 200}) {
		t.Fatalf("CompletedRanges = %+v", got)
	}
	if store.CompletedKeys() != 199 {
		t.Fatalf("CompletedKeys = %d, want 199", store.CompletedKeys())
	}
	if err := store.Sync(); err != nil {
		t.Fatalf("Sync: %v", err)
	}
	if err := store.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	reopened, err := progress.Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()
	if got := reopened.Ranges(); len(got) != 1 || got[0] != (progress.Range{Start: 1, End: 200}) {
		t.Fatalf("reopened ranges = %+v", got)
	}
}
