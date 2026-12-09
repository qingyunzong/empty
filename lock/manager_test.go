package lock_test

import (
	"context"
	"errors"
	"fmt"
	"math/rand"
	"os"
	"runtime"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-db91cd2230/lock"
)

func policyName(p lock.VictimPolicy) string {
	switch p {
	case lock.VictimLeastWork:
		return "least-work"
	case lock.VictimYoungest:
		return "youngest"
	case lock.VictimOldest:
		return "oldest"
	case lock.VictimRandom:
		return "random"
	default:
		return "unknown"
	}
}

func waitForCondition(t *testing.T, timeout time.Duration, cond func() bool, msg string) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if cond() {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatalf("condition not met within %s: %s", timeout, msg)
}

// TestCrossShardUpgradeCycle reproduces the exact incident in the spec: two
// coroutines each hold a shared lock on one shard and then request exclusive
// access to the other shard, forming a 2-node WFG cycle. The detector must
// preempt exactly one victim; the victim rolls back and the winner completes.
func TestCrossShardUpgradeCycle(t *testing.T) {
	for _, policy := range []lock.VictimPolicy{
		lock.VictimLeastWork, lock.VictimYoungest, lock.VictimOldest, lock.VictimRandom,
	} {
		t.Run(policyName(policy), func(t *testing.T) {
			runCrossShardCycle(t, policy)
		})
	}
}

func runCrossShardCycle(t *testing.T, policy lock.VictimPolicy) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	mgr := lock.NewManager(lock.WithVictimPolicy(policy), lock.WithRandomSeed(7))

	const shardA lock.ShardID = "shard-A"
	const shardB lock.ShardID = "shard-B"
	const txn1 lock.TxnID = "txn-1"
	const txn2 lock.TxnID = "txn-2"

	readyA := make(chan struct{})
	readyB := make(chan struct{})
	results := make(chan error, 2)
	var wg sync.WaitGroup

	start := func(txn lock.TxnID, home, other lock.ShardID, ready, peerReady chan struct{}) {
		wg.Add(1)
		go func() {
			defer wg.Done()
			if err := mgr.AcquireShared(ctx, txn, home); err != nil {
				results <- err
				return
			}
			close(ready)
			select {
			case <-peerReady:
			case <-ctx.Done():
				results <- ctx.Err()
				return
			}

			err := mgr.AcquireExclusive(ctx, txn, other)
			// Transaction rollback path, exactly like the engine: release every
			// lock this attempt holds after any terminal outcome.
			mgr.ReleaseAll(txn)
			mgr.Unregister(txn)
			results <- err
		}()
	}

	start(txn1, shardA, shardB, readyA, readyB)
	start(txn2, shardB, shardA, readyB, readyA)

	wg.Wait()
	close(results)

	successes, deadlocks, failures := 0, 0, 0
	for err := range results {
		switch {
		case err == nil:
			successes++
		case errors.Is(err, lock.ErrDeadlock):
			deadlocks++
			var derr *lock.DeadlockError
			if !errors.As(err, &derr) {
				t.Fatalf("deadlock error should be *DeadlockError, got %T", err)
			}
			if derr.Victim == "" || len(derr.Cycle) < 2 {
				t.Fatalf("malformed DeadlockError: %+v", derr)
			}
		default:
			failures++
			t.Errorf("unexpected result: %v", err)
		}
	}
	if successes != 1 || deadlocks != 1 || failures != 0 {
		t.Fatalf("expected exactly 1 success and 1 preempted victim, got success=%d deadlock=%d failure=%d",
			successes, deadlocks, failures)
	}
	stats := mgr.Stats()
	if stats.CyclesDetected == 0 || stats.VictimsPreempted == 0 {
		t.Fatalf("detector did not fire: %+v", stats)
	}
	if graph := mgr.WaitForGraph(); len(graph) != 0 {
		t.Fatalf("wait-for graph not drained after rollback: %v", graph)
	}
	if events := mgr.DeadlockEvents(); len(events) != int(stats.VictimsPreempted) {
		t.Fatalf("event buffer has %d events, stats say %d preemptions", len(events), stats.VictimsPreempted)
	}
}

// TestSameShardUpgradeCycle covers the literal shared->exclusive upgrade
// contention on one shard: two transactions both hold shared locks and both
// upgrade, forming a self-contained 2-cycle on the same shard.
func TestSameShardUpgradeCycle(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	mgr := lock.NewManager(lock.WithVictimPolicy(lock.VictimYoungest))
	const shard lock.ShardID = "single-shard"
	const t1 lock.TxnID = "up-1"
	const t2 lock.TxnID = "up-2"

	ready1 := make(chan struct{})
	ready2 := make(chan struct{})
	results := make(chan error, 2)
	var wg sync.WaitGroup

	upgrader := func(txn lock.TxnID, ready, peerReady chan struct{}) {
		wg.Add(1)
		go func() {
			defer wg.Done()
			if err := mgr.AcquireShared(ctx, txn, shard); err != nil {
				results <- err
				return
			}
			close(ready)
			<-peerReady
			err := mgr.AcquireExclusive(ctx, txn, shard)
			mgr.ReleaseAll(txn)
			mgr.Unregister(txn)
			results <- err
		}()
	}
	upgrader(t1, ready1, ready2)
	upgrader(t2, ready2, ready1)
	wg.Wait()
	close(results)

	var ok, dead int
	for err := range results {
		if err == nil {
			ok++
		} else if errors.Is(err, lock.ErrDeadlock) {
			dead++
		} else {
			t.Fatalf("unexpected error: %v", err)
		}
	}
	if ok != 1 || dead != 1 {
		t.Fatalf("same-shard upgrade cycle: expected 1 ok + 1 deadlock, got ok=%d dead=%d", ok, dead)
	}
	if got := mgr.Stats(); got.Upgrades != 1 {
		t.Fatalf("expected exactly one successful in-place upgrade, stats=%+v", got)
	}
}

func TestContextCancelRemovesWaiter(t *testing.T) {
	mgr := lock.NewManager()
	if err := mgr.AcquireShared(context.Background(), "holder", "s0"); err != nil {
		t.Fatalf("holder acquire: %v", err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	errCh := make(chan error, 1)
	go func() {
		errCh <- mgr.AcquireExclusive(ctx, "waiter", "s0")
	}()
	waitForCondition(t, time.Second, func() bool {
		return len(mgr.WaitForGraph()) == 1
	}, "waiter registered")
	cancel()
	select {
	case err := <-errCh:
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("expected context.Canceled, got %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("canceled waiter did not return")
	}
	if graph := mgr.WaitForGraph(); len(graph) != 0 {
		t.Fatalf("canceled waiter still in graph: %v", graph)
	}
	mgr.ReleaseAll("holder")
	if stats := mgr.Stats(); stats.CanceledWaits != 1 {
		t.Fatalf("expected 1 canceled wait, stats=%+v", stats)
	}
}

func TestReleaseWakesQueuedExclusive(t *testing.T) {
	mgr := lock.NewManager()
	if err := mgr.AcquireShared(context.Background(), "reader", "s0"); err != nil {
		t.Fatal(err)
	}
	done := make(chan error, 1)
	go func() {
		done <- mgr.AcquireExclusive(context.Background(), "writer", "s0")
	}()
	waitForCondition(t, time.Second, func() bool {
		return len(mgr.WaitForGraph()) == 1
	}, "writer waiting")
	mgr.Release("reader", "s0")
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("writer should be granted after release: %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("writer was not woken after release")
	}
	mgr.ReleaseAll("writer")
	mgr.Unregister("writer")
	mgr.Unregister("reader")
}

// runUpgradeTxn executes one random read-all-then-upgrade-all transaction with
// deadlock retry, mirroring the engine workload at the lock layer.
func runUpgradeTxn(ctx context.Context, mgr *lock.Manager, txn lock.TxnID, shardCount int, rng *rand.Rand) error {
	k := 2 + rng.Intn(3) // 2..4 distinct shards
	perm := rng.Perm(shardCount)[:k]
	readOrder := make([]lock.ShardID, k)
	writeOrder := make([]lock.ShardID, k)
	for i, idx := range perm {
		readOrder[i] = lock.ShardID(fmt.Sprintf("shard-%d", idx))
		writeOrder[i] = readOrder[i]
	}
	rng.Shuffle(k, func(i, j int) { writeOrder[i], writeOrder[j] = writeOrder[j], writeOrder[i] })

	for attempt := 1; attempt <= 500; attempt++ {
		if err := ctx.Err(); err != nil {
			return err
		}
		retry, err := func() (bool, error) {
			for _, sid := range readOrder {
				if err := mgr.AcquireShared(ctx, txn, sid); err != nil {
					mgr.ReleaseAll(txn)
					return errors.Is(err, lock.ErrDeadlock), err
				}
			}
			for _, sid := range writeOrder {
				if err := mgr.AcquireExclusive(ctx, txn, sid); err != nil {
					mgr.ReleaseAll(txn)
					return errors.Is(err, lock.ErrDeadlock), err
				}
			}
			// Bounded critical section to widen the conflict window.
			if rng.Intn(4) == 0 {
				time.Sleep(time.Duration(rng.Intn(20)) * time.Microsecond)
			}
			mgr.ReleaseAll(txn)
			mgr.Unregister(txn)
			return false, nil
		}()
		if err != nil {
			if retry {
				runtime.Gosched()
				// Small jittered backoff breaks the retry thundering herd.
				backoff := time.Duration(attempt%8) * 50 * time.Microsecond
				backoff += time.Duration(rng.Intn(100)) * time.Microsecond
				select {
				case <-time.After(backoff):
				case <-ctx.Done():
					return ctx.Err()
				}
				continue
			}
			return err
		}
		return nil
	}
	return fmt.Errorf("txn %s exhausted retries", txn)
}

// TestStressUpgradeConflict is the high-frequency lock-upgrade conflict
// stress. It runs many coroutines performing random multi-shard shared-read /
// exclusive-upgrade plans; the WFG detector must break every cycle so all
// transactions finish with zero hangs. Run with -race for race detection.
func TestStressUpgradeConflict(t *testing.T) {
	// Defaults stay race-friendly for `go test -race ./...`; scale up with
	// LOCK_STRESS_GOROUTINES / LOCK_STRESS_ITERATIONS for dedicated long runs.
	goroutines := envInt("LOCK_STRESS_GOROUTINES", 16)
	iterations := envInt("LOCK_STRESS_ITERATIONS", 60)
	if testing.Short() {
		goroutines, iterations = 4, 10
	}
	const shardCount = 8

	timeoutSec := envInt("LOCK_STRESS_TIMEOUT", 120)
	ctx, cancel := context.WithTimeout(context.Background(), time.Duration(timeoutSec)*time.Second)
	defer cancel()
	mgr := lock.NewManager(
		lock.WithVictimPolicy(lock.VictimLeastWork),
		lock.WithRandomSeed(20261209),
		lock.WithEventBuffer(4096),
	)

	start := make(chan struct{})
	var wg sync.WaitGroup
	var completed, deadlockAttempts, hardErrors atomic.Int64
	var firstHardError atomic.Value // string

	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(9000 + g)))
			<-start
			for i := 0; i < iterations; i++ {
				txn := lock.TxnID(fmt.Sprintf("g%02d-i%04d", g, i))
				before := mgr.Stats().VictimsPreempted
				err := runUpgradeTxn(ctx, mgr, txn, shardCount, rng)
				after := mgr.Stats().VictimsPreempted
				if after > before {
					deadlockAttempts.Add(1)
				}
				if err != nil {
					hardErrors.Add(1)
					firstHardError.Store(err.Error())
					return
				}
				completed.Add(1)
			}
		}(g)
	}
	close(start)

	wg.Wait()
	cancel()

	if hardErrors.Load() != 0 {
		t.Fatalf("hard errors=%d first=%v; stats=%+v graph=%v",
			hardErrors.Load(), firstHardError.Load(), mgr.Stats(), mgr.WaitForGraph())
	}
	want := int64(goroutines * iterations)
	if completed.Load() != want {
		t.Fatalf("completed %d/%d transactions", completed.Load(), want)
	}
	stats := mgr.Stats()
	t.Logf("stress done: txns=%d deadlock-involved-txns=%d cycles=%d victims=%d upgrades=%d waits=%d",
		completed.Load(), deadlockAttempts.Load(), stats.CyclesDetected, stats.VictimsPreempted,
		stats.Upgrades, stats.WaitRegistrations)
	if stats.CyclesDetected == 0 {
		t.Fatal("expected WFG cycles under high-frequency upgrade conflict; detector never fired")
	}
	if stats.VictimsPreempted == 0 {
		t.Fatal("expected immediate victim preemptions")
	}
	if graph := mgr.WaitForGraph(); len(graph) != 0 {
		t.Fatalf("residual wait graph indicates a deadlock: %v", graph)
	}
	if held := mgr.HeldLocks(); len(held) != 0 {
		t.Fatalf("residual held locks after stress: %v", held)
	}
}

func envInt(key string, fallback int) int {
	if v := os.Getenv(key); v != "" {
		var n int
		if _, err := fmt.Sscanf(v, "%d", &n); err == nil && n > 0 {
			return n
		}
	}
	return fallback
}
