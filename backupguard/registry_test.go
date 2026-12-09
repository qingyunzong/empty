package backupguard

import (
	"errors"
	"testing"
)

func TestRegistryRetentionFenceIsMinimumCursor(t *testing.T) {
	registry := NewRegistry()
	first, err := registry.Register("first", Checkpoint{
		NextSeq: 11, LastSeq: 10, LastHash: Hash{1},
	})
	if err != nil {
		t.Fatal(err)
	}
	second, err := registry.Register("second", Checkpoint{
		NextSeq: 8, LastSeq: 7, LastHash: Hash{2},
	})
	if err != nil {
		t.Fatal(err)
	}

	if got := registry.SafeThrough(); got != 7 {
		t.Fatalf("SafeThrough = %d, want 7", got)
	}

	next := Checkpoint{NextSeq: 9, LastSeq: 8, LastHash: Hash{3}}
	if err := second.Confirm(next); err != nil {
		t.Fatal(err)
	}
	if got := registry.SafeThrough(); got != 8 {
		t.Fatalf("SafeThrough after confirm = %d, want 8", got)
	}

	if err := first.Confirm(Checkpoint{NextSeq: 12, LastSeq: 11, LastHash: Hash{4}}); err != nil {
		t.Fatal(err)
	}
	if got := registry.SafeThrough(); got != 8 {
		t.Fatalf("SafeThrough changed unexpectedly = %d", got)
	}

	if !registry.Unregister("second") {
		t.Fatal("unregister returned false for existing cursor")
	}
	if got := registry.SafeThrough(); got != 11 {
		t.Fatalf("SafeThrough after unregister = %d, want 11", got)
	}
	if registry.Len() != 1 {
		t.Fatalf("Len = %d, want 1", registry.Len())
	}
}

func TestRegistryTryRegisterNonBlockingBarrier(t *testing.T) {
	registry := NewRegistry()

	registry.mu.RLock()
	_, err := registry.TryRegister("blocked", InitialCheckpoint())
	if !errors.Is(err, ErrRegistrationBusy) {
		t.Fatalf("TryRegister under truncation read lock error = %v, want ErrRegistrationBusy", err)
	}
	registry.mu.RUnlock()

	cursor, err := registry.TryRegister("first", InitialCheckpoint())
	if err != nil {
		t.Fatalf("TryRegister without barrier: %v", err)
	}
	if cursor.ID() != "first" {
		t.Fatalf("cursor ID = %q", cursor.ID())
	}

	_, err = registry.TryRegister("first", InitialCheckpoint())
	if !errors.Is(err, ErrCursorExists) {
		t.Fatalf("duplicate TryRegister error = %v, want ErrCursorExists", err)
	}

	lock := NewRegistrationLock()
	if !lock.TryLock() {
		t.Fatal("first TryLock failed")
	}
	if lock.TryLock() {
		t.Fatal("second TryLock succeeded while lock held")
	}
	lock.Unlock()
	if !lock.TryLock() {
		t.Fatal("TryLock after unlock failed")
	}
	lock.Unlock()
}

func TestCursorConfirmRejectsGapsAndStalePositions(t *testing.T) {
	cursor := newCursor("cursor", InitialCheckpoint())
	if err := cursor.Confirm(Checkpoint{NextSeq: 3, LastSeq: 2, LastHash: Hash{1}}); !errors.Is(err, ErrCheckpointGap) {
		t.Fatalf("jump confirmation error = %v, want ErrCheckpointGap", err)
	}

	first := Checkpoint{NextSeq: 2, LastSeq: 1, LastHash: Hash{1}}
	if err := cursor.Confirm(first); err != nil {
		t.Fatal(err)
	}
	if err := cursor.Confirm(first); !errors.Is(err, ErrCheckpointGap) {
		t.Fatalf("repeat confirmation error = %v, want ErrCheckpointGap", err)
	}
}
