package barrier

import (
	"context"
	"errors"
	"sync"
	"testing"
	"time"
)

func TestClockIssuesUniqueMonotonicStamps(t *testing.T) {
	clock := NewClock()
	const goroutines = 16
	const perGoroutine = 1000

	var wg sync.WaitGroup
	stamps := make(chan uint64, goroutines*perGoroutine)
	for i := 0; i < goroutines; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := 0; j < perGoroutine; j++ {
				stamps <- clock.Now().Logical
			}
		}()
	}
	wg.Wait()
	close(stamps)

	seen := make(map[uint64]struct{}, goroutines*perGoroutine)
	for logical := range stamps {
		if _, exists := seen[logical]; exists {
			t.Fatalf("duplicate monotonic logical value %d", logical)
		}
		seen[logical] = struct{}{}
	}
	if len(seen) != goroutines*perGoroutine {
		t.Fatalf("expected %d stamps, got %d", goroutines*perGoroutine, len(seen))
	}

	clock.Restore(100)
	if got := clock.Next(); got != 16001 {
		t.Fatalf("unexpected restored next value: %d", got)
	}
	clock.Restore(1)
	if got := clock.Current(); got != 16001 {
		t.Fatalf("clock moved backwards: %d", got)
	}
}

func TestBarrierWakesWhenSequenceReached(t *testing.T) {
	barrier := New()
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()

	done := make(chan error, 1)
	go func() { done <- barrier.Wait(ctx, 42) }()

	time.Sleep(20 * time.Millisecond)
	barrier.Advance(41)
	select {
	case err := <-done:
		t.Fatalf("waiter woke before fence: %v", err)
	case <-time.After(30 * time.Millisecond):
	}

	barrier.Advance(42)
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("Wait returned error: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("barrier waiter was not awakened")
	}

	if !barrier.Ready(42) || barrier.Reached() != 42 {
		t.Fatalf("barrier state wrong: reached=%d ready=%v", barrier.Reached(), barrier.Ready(42))
	}
}

func TestBarrierWaitContextCancel(t *testing.T) {
	barrier := New()
	ctx, cancel := context.WithCancel(context.Background())
	errCh := make(chan error, 1)
	go func() { errCh <- barrier.Wait(ctx, 99) }()

	cancel()
	select {
	case err := <-errCh:
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("expected context.Canceled, got %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("canceled waiter did not return")
	}

	barrier.Advance(99)
	if err := barrier.Wait(context.Background(), 99); err != nil {
		t.Fatalf("barrier not reusable after cancel: %v", err)
	}
}
