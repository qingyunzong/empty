package intervallock_test

import (
	"context"
	"errors"
	"fmt"
	"math/rand"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-bd3f929951/intervallock"
)

type acquireOutcome struct {
	lock *intervallock.Lock
	err  error
}

func asyncAcquire(m *intervallock.Manager, ctx context.Context, txnID string, r intervallock.Range, mode intervallock.Mode) <-chan acquireOutcome {
	ch := make(chan acquireOutcome, 1)
	go func() {
		lock, err := m.Acquire(ctx, txnID, r, mode)
		ch <- acquireOutcome{lock: lock, err: err}
	}()
	return ch
}

func waitForWaiters(t *testing.T, m *intervallock.Manager, want uint64) {
	t.Helper()
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if m.Stats().WaitingWaiters == want {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatalf("waiting waiters = %d, want %d, stats=%+v", m.Stats().WaitingWaiters, want, m.Stats())
}

func waitOutcome(t *testing.T, ch <-chan acquireOutcome, timeout time.Duration) acquireOutcome {
	t.Helper()
	select {
	case outcome := <-ch:
		return outcome
	case <-time.After(timeout):
		t.Fatal("timed out waiting for lock acquisition")
		return acquireOutcome{}
	}
}

func assertNoOutcome(t *testing.T, ch <-chan acquireOutcome, wait time.Duration) {
	t.Helper()
	select {
	case outcome := <-ch:
		t.Fatalf("unexpected acquisition result: lock=%+v err=%v", outcome.lock, outcome.err)
	case <-time.After(wait):
	}
}

func TestSharedLocksCompatibleAndExclusiveWaits(t *testing.T) {
	m := intervallock.NewManager()
	ctx := context.Background()

	first, err := m.Acquire(ctx, "scan-1", intervallock.HalfOpenRange("a", "z"), intervallock.ModeShared)
	if err != nil {
		t.Fatal(err)
	}
	second, err := m.Acquire(ctx, "scan-2", intervallock.PrefixRange("k"), intervallock.ModeShared)
	if err != nil {
		t.Fatal(err)
	}

	writer := asyncAcquire(m, ctx, "writer", intervallock.PointRange("k-42"), intervallock.ModeExclusive)
	waitForWaiters(t, m, 1)
	assertNoOutcome(t, writer, 25*time.Millisecond)

	if err := m.Release(first); err != nil {
		t.Fatal(err)
	}
	assertNoOutcome(t, writer, 25*time.Millisecond)
	if err := m.Release(second); err != nil {
		t.Fatal(err)
	}

	outcome := waitOutcome(t, writer, 2*time.Second)
	if outcome.err != nil || outcome.lock == nil {
		t.Fatalf("writer acquisition failed: %+v", outcome)
	}
	if err := m.Release(outcome.lock); err != nil {
		t.Fatal(err)
	}
	stats := m.Stats()
	if stats.ActiveLocks != 0 || stats.WaitingWaiters != 0 {
		t.Fatalf("locks leaked: %+v", stats)
	}
}

func TestQueueWakeupPreservesConflictOrder(t *testing.T) {
	m := intervallock.NewManager()
	ctx := context.Background()

	holder, err := m.Acquire(ctx, "holder", intervallock.PointRange("k-1"), intervallock.ModeExclusive)
	if err != nil {
		t.Fatal(err)
	}
	scanner := asyncAcquire(m, ctx, "scanner", intervallock.PrefixRange("k"), intervallock.ModeShared)
	waitForWaiters(t, m, 1)
	writer := asyncAcquire(m, ctx, "writer", intervallock.PointRange("k-1"), intervallock.ModeExclusive)
	waitForWaiters(t, m, 2)

	if err := m.Release(holder); err != nil {
		t.Fatal(err)
	}
	scanOutcome := waitOutcome(t, scanner, 2*time.Second)
	if scanOutcome.err != nil || scanOutcome.lock == nil {
		t.Fatalf("scanner did not wake: %+v", scanOutcome)
	}
	assertNoOutcome(t, writer, 25*time.Millisecond)

	if err := m.Release(scanOutcome.lock); err != nil {
		t.Fatal(err)
	}
	writeOutcome := waitOutcome(t, writer, 2*time.Second)
	if writeOutcome.err != nil || writeOutcome.lock == nil {
		t.Fatalf("writer did not wake after scanner release: %+v", writeOutcome)
	}
	if err := m.Release(writeOutcome.lock); err != nil {
		t.Fatal(err)
	}
}

func TestReleaseTxnWakesAllWaitingTransactions(t *testing.T) {
	m := intervallock.NewManager()
	ctx := context.Background()
	holder, err := m.Acquire(ctx, "holder", intervallock.FullRange(), intervallock.ModeExclusive)
	if err != nil {
		t.Fatal(err)
	}
	first := asyncAcquire(m, ctx, "waiter-1", intervallock.PointRange("a"), intervallock.ModeShared)
	second := asyncAcquire(m, ctx, "waiter-2", intervallock.PointRange("b"), intervallock.ModeShared)
	waitForWaiters(t, m, 2)

	if count := m.ReleaseTxn("holder"); count != 1 {
		t.Fatalf("ReleaseTxn released %d locks, want 1", count)
	}
	for _, ch := range []<-chan acquireOutcome{first, second} {
		outcome := waitOutcome(t, ch, 2*time.Second)
		if outcome.err != nil || outcome.lock == nil {
			t.Fatalf("waiter did not wake: %+v", outcome)
		}
		if err := m.Release(outcome.lock); err != nil {
			t.Fatal(err)
		}
	}
	if stats := m.Stats(); stats.ActiveLocks != 0 || stats.WaitingWaiters != 0 {
		t.Fatalf("locks leaked after ReleaseTxn: %+v", stats)
	}
	_ = holder
}

func TestContextCancelRemovesWaiter(t *testing.T) {
	m := intervallock.NewManager()
	holder, err := m.Acquire(context.Background(), "holder", intervallock.PointRange("k"), intervallock.ModeExclusive)
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	waiter := asyncAcquire(m, ctx, "canceled", intervallock.PointRange("k"), intervallock.ModeExclusive)
	waitForWaiters(t, m, 1)
	cancel()
	outcome := waitOutcome(t, waiter, 2*time.Second)
	if !errors.Is(outcome.err, context.Canceled) {
		t.Fatalf("err = %v, want context.Canceled", outcome.err)
	}
	if stats := m.Stats(); stats.WaitingWaiters != 0 {
		t.Fatalf("canceled waiter remains queued: %+v", stats)
	}
	if err := m.Release(holder); err != nil {
		t.Fatal(err)
	}
}

func TestDeadlockCycleIsDetectedAndBroken(t *testing.T) {
	m := intervallock.NewManager()
	ctx := context.Background()

	lockA, err := m.Acquire(ctx, "A", intervallock.PointRange("a"), intervallock.ModeExclusive)
	if err != nil {
		t.Fatal(err)
	}
	lockB, err := m.Acquire(ctx, "B", intervallock.PointRange("b"), intervallock.ModeExclusive)
	if err != nil {
		t.Fatal(err)
	}

	waitA := asyncAcquire(m, ctx, "A", intervallock.PointRange("b"), intervallock.ModeExclusive)
	waitForWaiters(t, m, 1)
	waitB := asyncAcquire(m, ctx, "B", intervallock.PointRange("a"), intervallock.ModeExclusive)

	victim := waitOutcome(t, waitB, 2*time.Second)
	if !errors.Is(victim.err, intervallock.ErrDeadlock) {
		t.Fatalf("newer cyclic waiter should be deadlock victim, got %+v", victim)
	}

	if count := m.ReleaseTxn("B"); count != 1 {
		t.Fatalf("rollback B released %d original locks, want 1", count)
	}
	winner := waitOutcome(t, waitA, 2*time.Second)
	if winner.err != nil || winner.lock == nil {
		t.Fatalf("remaining cycle waiter should wake after victim rollback: %+v", winner)
	}

	m.ReleaseTxn("A")
	m.ReleaseTxn("B")
	if stats := m.Stats(); stats.ActiveLocks != 0 || stats.WaitingWaiters != 0 || stats.DeadlocksBroken != 1 {
		t.Fatalf("unexpected final stats: %+v", stats)
	}
	_ = lockA
	_ = lockB
}

func TestRandomManagerContentionRace(t *testing.T) {
	m := intervallock.NewManager()
	goroutines := 32
	iterations := 60
	if testing.Short() {
		goroutines = 8
		iterations = 20
	}
	ranges := []intervallock.Range{
		intervallock.PointRange("k-00"),
		intervallock.HalfOpenRange("k-00", "k-02"),
		intervallock.PrefixRange("k-01"),
		intervallock.FullRange(),
	}
	modes := []intervallock.Mode{
		intervallock.ModeShared,
		intervallock.ModeExclusive,
		intervallock.ModeInsertIntent,
	}

	var wg sync.WaitGroup
	errCh := make(chan error, goroutines*iterations)
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(g)*1009 + 17))
			for i := 0; i < iterations; i++ {
				r := ranges[rng.Intn(len(ranges))]
				mode := modes[rng.Intn(len(modes))]
				ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
				lock, err := m.Acquire(ctx, fmt.Sprintf("g-%d-i-%d", g, i), r, mode)
				cancel()
				if err != nil {
					errCh <- fmt.Errorf("g=%d i=%d: %w", g, i, err)
					return
				}
				if rng.Intn(4) == 0 {
					time.Sleep(time.Duration(rng.Intn(20)) * time.Microsecond)
				}
				if err := m.Release(lock); err != nil {
					errCh <- err
					return
				}
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Error(err)
	}
	if stats := m.Stats(); stats.ActiveLocks != 0 || stats.WaitingWaiters != 0 {
		t.Fatalf("random contention leaked locks: %+v", stats)
	}
}

func TestAcquireManySortedBatchesNoDeadlock(t *testing.T) {
	m := intervallock.NewManager()
	const batches = 24
	const perBatch = 50
	var wg sync.WaitGroup
	errCh := make(chan error, batches)
	for g := 0; g < batches; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(g)*7919 + 3))
			for i := 0; i < perBatch; i++ {
				count := 1 + rng.Intn(5)
				requests := make([]intervallock.Request, 0, count)
				for j := 0; j < count; j++ {
					key := fmt.Sprintf("k-%02d", rng.Intn(16))
					requests = append(requests, intervallock.Request{
						Range: intervallock.PointRange(key),
						Mode:  intervallock.ModeExclusive,
					})
				}
				ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
				locks, err := m.AcquireMany(ctx, fmt.Sprintf("batch-%d-%d", g, i), requests)
				cancel()
				if err != nil {
					errCh <- fmt.Errorf("batch %d iteration %d: %w", g, i, err)
					return
				}
				for _, lock := range locks {
					if err := m.Release(lock); err != nil {
						errCh <- err
						return
					}
				}
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Error(err)
	}
	if stats := m.Stats(); stats.ActiveLocks != 0 || stats.WaitingWaiters != 0 || stats.DeadlocksBroken != 0 {
		t.Fatalf("sorted batch stats unexpected: %+v", stats)
	}
}
