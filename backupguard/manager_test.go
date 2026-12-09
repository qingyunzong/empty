package backupguard

import (
	"context"
	"errors"
	"testing"
)

func TestOpenSessionRegistrationLockIsExclusiveAndReusable(t *testing.T) {
	ctx := context.Background()
	manager := NewManager(NewSegmentLog(), NewRegistry(), NewMemoryCheckpointStore())

	first, err := manager.OpenSession(ctx, "same-cursor")
	if err != nil {
		t.Fatalf("first OpenSession: %v", err)
	}
	second, err := manager.OpenSession(ctx, "same-cursor")
	if !errors.Is(err, ErrRegistrationBusy) {
		t.Fatalf("concurrent OpenSession error = %v, want ErrRegistrationBusy", err)
	}
	if second != nil {
		t.Fatal("failed OpenSession returned a non-nil session")
	}
	if registryLen := manager.Registry().Len(); registryLen != 1 {
		t.Fatalf("registry length while session open = %d, want 1", registryLen)
	}

	if err := first.Close(); err != nil {
		t.Fatalf("first Close: %v", err)
	}
	if registryLen := manager.Registry().Len(); registryLen != 0 {
		t.Fatalf("registry length after Close = %d, want 0", registryLen)
	}

	reopened, err := manager.OpenSession(ctx, "same-cursor")
	if err != nil {
		t.Fatalf("reopen after Close: %v", err)
	}
	if err := reopened.Close(); err != nil {
		t.Fatalf("reopened Close: %v", err)
	}
}

func TestManagerUsesDurableCheckpointOnOpen(t *testing.T) {
	ctx := context.Background()
	log := NewSegmentLog()
	publishSegments(t, log, 3)
	store := NewMemoryCheckpointStore()
	checkpoint := mustCheckpointAt(t, log, 2)
	if err := store.SaveCheckpoint(ctx, "durable", checkpoint); err != nil {
		t.Fatal(err)
	}

	session, err := NewManager(log, NewRegistry(), store).OpenSession(ctx, "durable")
	if err != nil {
		t.Fatal(err)
	}
	defer session.Close()
	if got := session.Checkpoint(); got.NextSeq != 3 || got.LastSeq != 2 {
		t.Fatalf("opened checkpoint = %+v, want resume at next=3", got)
	}
}
