package mvccwatermark

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func TestLandmarkAtomicRoundTrip(t *testing.T) {
	path := filepath.Join(t.TempDir(), "nested", "cleanup.landmark")
	store, err := NewLandmarkStore(path)
	if err != nil {
		t.Fatalf("NewLandmarkStore: %v", err)
	}

	saved, err := store.Advance(StageCommitted, 100, 42)
	if err != nil {
		t.Fatalf("Advance: %v", err)
	}
	if saved.Epoch != 1 || saved.Boundary != 100 || saved.Watermark != 42 {
		t.Fatalf("unexpected saved landmark: %+v", saved)
	}

	reopened, err := NewLandmarkStore(path)
	if err != nil {
		t.Fatalf("reopen store: %v", err)
	}
	loaded, err := reopened.Load()
	if err != nil {
		t.Fatalf("Load: %v", err)
	}
	if loaded != saved {
		t.Fatalf("loaded landmark %+v != saved %+v", loaded, saved)
	}
}

func TestLandmarkMissingAndCorrupt(t *testing.T) {
	path := filepath.Join(t.TempDir(), "cleanup.landmark")
	store, err := NewLandmarkStore(path)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.Load(); !errors.Is(err, ErrLandmarkNotFound) {
		t.Fatalf("Load missing error = %v, want ErrLandmarkNotFound", err)
	}

	if _, err := store.Advance(StagePrepared, 7, 3); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(`{"format_version":1,"epoch":1,"stage":"committed","boundary":7,"watermark":3,"checksum":1}`), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, err := store.Load(); !errors.Is(err, ErrLandmarkChecksum) {
		t.Fatalf("Load corrupt error = %v, want ErrLandmarkChecksum", err)
	}
}

func TestLandmarkEpochAndBoundaryMonotonic(t *testing.T) {
	store, err := NewLandmarkStore(filepath.Join(t.TempDir(), "lm"))
	if err != nil {
		t.Fatal(err)
	}
	first, err := store.Advance(StagePrepared, 10, 4)
	if err != nil {
		t.Fatal(err)
	}
	second, err := store.Advance(StageCommitted, 12, 5)
	if err != nil {
		t.Fatalf("monotonic advance failed: %v", err)
	}
	if second.Epoch != first.Epoch+1 {
		t.Fatalf("epoch = %d, want %d", second.Epoch, first.Epoch+1)
	}
	if _, err := store.Advance(StageCommitted, 9, 5); err == nil {
		t.Fatal("boundary regression unexpectedly accepted")
	}
}

func TestRecoveryWatermarkUsesPersistedFloorAfterCrash(t *testing.T) {
	path := filepath.Join(t.TempDir(), "recovery.landmark")
	store, err := NewLandmarkStore(path)
	if err != nil {
		t.Fatal(err)
	}
	previous, err := store.Advance(StageCommitted, 80, 17)
	if err != nil {
		t.Fatal(err)
	}

	recoveredStore, err := NewLandmarkStore(path)
	if err != nil {
		t.Fatal(err)
	}
	loaded, err := recoveredStore.Load()
	if err != nil {
		t.Fatal(err)
	}
	if loaded.Epoch != previous.Epoch {
		t.Fatalf("epoch changed after reopen")
	}

	freshRegistry := NewRegistry()
	if got := RecoveryWatermark(loaded, freshRegistry); got != loaded.Watermark {
		t.Fatalf("recovery watermark = %d, want persisted floor %d", got, loaded.Watermark)
	}

	active := freshRegistry.Begin()
	defer active.Release()
	if got := RecoveryWatermark(loaded, freshRegistry); got != minSeq(active.Seq(), loaded.Watermark) {
		t.Fatalf("combined recovery watermark = %d", got)
	}
}
