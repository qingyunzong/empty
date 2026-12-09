package backupguard

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func TestMemoryCheckpointStoreRoundTrip(t *testing.T) {
	store := NewMemoryCheckpointStore()
	ctx := context.Background()
	id := CursorID("backup/with spaces")
	checkpoint := Checkpoint{NextSeq: 43, LastSeq: 42, LastHash: Hash{0xab}}

	if _, err := store.LoadCheckpoint(ctx, id); !errors.Is(err, ErrCheckpointNotFound) {
		t.Fatalf("Load missing error = %v", err)
	}
	if err := store.SaveCheckpoint(ctx, id, checkpoint); err != nil {
		t.Fatal(err)
	}
	got, err := store.LoadCheckpoint(ctx, id)
	if err != nil {
		t.Fatal(err)
	}
	if got != checkpoint {
		t.Fatalf("checkpoint = %+v, want %+v", got, checkpoint)
	}
	if err := store.SaveCheckpoint(ctx, id, Checkpoint{NextSeq: 0}); err == nil {
		t.Fatal("invalid checkpoint was saved")
	}
}

func TestFileCheckpointStoreAtomicRoundTrip(t *testing.T) {
	ctx := context.Background()
	dir := t.TempDir()
	store, err := NewFileCheckpointStore(dir)
	if err != nil {
		t.Fatal(err)
	}

	id := CursorID("../unsafe/id")
	checkpoint := Checkpoint{NextSeq: 129, LastSeq: 128, LastHash: Hash{0xcd}}
	if err := store.SaveCheckpoint(ctx, id, checkpoint); err != nil {
		t.Fatal(err)
	}
	got, err := store.LoadCheckpoint(ctx, id)
	if err != nil {
		t.Fatal(err)
	}
	if got.NextSeq != checkpoint.NextSeq || got.LastSeq != checkpoint.LastSeq || got.LastHash != checkpoint.LastHash {
		t.Fatalf("round trip mismatch: %+v", got)
	}

	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	for _, entry := range entries {
		if filepath.Ext(entry.Name()) == ".tmp" {
			t.Fatalf("temporary checkpoint file remains: %s", entry.Name())
		}
	}
}
