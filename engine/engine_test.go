package engine_test

import (
	"context"
	"errors"
	"fmt"
	"math/rand"
	"os"
	"reflect"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-db91cd2230/engine"
	"prescreen.local/ps-db91cd2230/lock"
)

const (
	testShardCount = 8
	testAcctsPer   = 4
	testInitial    = int64(10_000_000)
)

func accountShard(i int) lock.ShardID {
	return lock.ShardID(fmt.Sprintf("shard-%d", i%testShardCount))
}

func accountKey(i int) string {
	return fmt.Sprintf("acct-%02d", i)
}

func totalAccounts() int { return testShardCount * testAcctsPer }

func seedAccounts() map[lock.ShardID]map[string]int64 {
	seed := make(map[lock.ShardID]map[string]int64, testShardCount)
	for s := 0; s < testShardCount; s++ {
		seed[lock.ShardID(fmt.Sprintf("shard-%d", s))] = make(map[string]int64, testAcctsPer)
	}
	for i := 0; i < totalAccounts(); i++ {
		seed[accountShard(i)][accountKey(i)] = testInitial
	}
	return seed
}

func transferRequest(rng *rand.Rand, from, to int, amount int64, shuffle bool) engine.Request {
	debit := engine.BranchRequest{Shard: accountShard(from), Key: accountKey(from), Delta: -amount}
	credit := engine.BranchRequest{Shard: accountShard(to), Key: accountKey(to), Delta: amount}
	branches := []engine.BranchRequest{debit, credit}
	if shuffle && rng.Intn(2) == 0 {
		branches[0], branches[1] = branches[1], branches[0]
	}
	return engine.Request{Branches: branches}
}

func assertBalancesNonNegative(t *testing.T, snap map[lock.ShardID]map[string]int64) {
	t.Helper()
	for sid, kv := range snap {
		for key, value := range kv {
			if value < 0 {
				t.Fatalf("negative balance %s/%s=%d", sid, key, value)
			}
		}
	}
}

func TestSequentialCompositeTransfer(t *testing.T) {
	dir := t.TempDir()
	seed := seedAccounts()
	e, err := engine.Open(dir, engine.WithSeed(seed), engine.WithWALSync(true))
	if err != nil {
		t.Fatalf("open engine: %v", err)
	}
	defer e.Close()

	ctx := context.Background()
	req := transferRequest(rand.New(rand.NewSource(1)), 0, 1, 123, false)
	req.ID = "seq-tx-1"
	report, err := e.UpdateWithRetry(ctx, req, 10)
	if err != nil {
		t.Fatalf("transfer: %v", err)
	}
	if report.Attempts != 1 {
		t.Fatalf("sequential transfer should succeed on first attempt, got %+v", report)
	}
	got, err := e.Balance(ctx, accountShard(0), accountKey(0))
	if err != nil {
		t.Fatalf("balance debit: %v", err)
	}
	if got != testInitial-123 {
		t.Fatalf("debit balance = %d, want %d", got, testInitial-123)
	}
	got, err = e.Balance(ctx, accountShard(1), accountKey(1))
	if err != nil {
		t.Fatalf("balance credit: %v", err)
	}
	if got != testInitial+123 {
		t.Fatalf("credit balance = %d, want %d", got, testInitial+123)
	}
	if sum := e.TotalSum(); sum != int64(totalAccounts())*testInitial {
		t.Fatalf("total sum changed: %d", sum)
	}
}

// TestEngineConcurrentTransfersAtomic is the end-to-end high-frequency stress:
// many coroutines issue randomized cross-shard composite transfers with
// shuffled branch order; deadlocks are preempted and retried by the engine.
// Afterward the live tables must satisfy conservation/non-negativity and must
// be byte-for-byte reconstructible from the WAL via restart recovery. Run with
// -race for race detection.
func TestEngineConcurrentTransfersAtomic(t *testing.T) {
	goroutines := envInt("ENGINE_STRESS_GOROUTINES", 24)
	iterations := envInt("ENGINE_STRESS_ITERATIONS", 50)
	if testing.Short() {
		goroutines, iterations = 6, 10
	}

	dir := t.TempDir()
	seed := seedAccounts()
	e, err := engine.Open(dir,
		engine.WithSeed(seed),
		engine.WithWALSync(false),
		engine.WithLockPolicy(lock.VictimLeastWork),
		engine.WithLockEventBuffer(8192),
	)
	if err != nil {
		t.Fatalf("open engine: %v", err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 120*time.Second)
	defer cancel()

	var wg sync.WaitGroup
	var successes, retryAttempts, bizRejects, hardErrors atomic.Int64
	var firstHard atomic.Value

	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(4242 + g)))
			for i := 0; i < iterations; i++ {
				from := rng.Intn(totalAccounts())
				to := rng.Intn(totalAccounts())
				for to == from {
					to = rng.Intn(totalAccounts())
				}
				amount := int64(1 + rng.Intn(200))
				req := transferRequest(rng, from, to, amount, true)
				report, err := e.UpdateWithRetry(ctx, req, 256)
				if err != nil {
					if errors.Is(err, engine.ErrInsufficientFunds) {
						bizRejects.Add(1)
						continue
					}
					hardErrors.Add(1)
					firstHard.Store(err.Error())
					return
				}
				successes.Add(1)
				retryAttempts.Add(int64(report.DeadlockAborts))
			}
		}(g)
	}
	wg.Wait()

	if hardErrors.Load() != 0 {
		t.Fatalf("engine stress hard errors=%d first=%v\nlock stats=%+v\nwfg=%v",
			hardErrors.Load(), firstHard.Load(), e.Manager().Stats(), e.Manager().WaitForGraph())
	}
	want := int64(goroutines * iterations)
	if successes.Load() != want {
		t.Fatalf("successful transfers=%d want %d (biz rejects=%d retries=%d)",
			successes.Load(), want, bizRejects.Load(), retryAttempts.Load())
	}

	initialTotal := int64(totalAccounts()) * testInitial
	if sum := e.TotalSum(); sum != initialTotal {
		t.Fatalf("conservation violated: total=%d initial=%d", sum, initialTotal)
	}
	snap := e.Snapshot()
	assertBalancesNonNegative(t, snap)

	stats := e.Manager().Stats()
	t.Logf("engine stress: transfers=%d deadlock-retries=%d cycles=%d victims=%d upgrades=%d",
		successes.Load(), retryAttempts.Load(), stats.CyclesDetected,
		stats.VictimsPreempted, stats.Upgrades)
	if stats.CyclesDetected == 0 {
		t.Fatal("end-to-end stress did not trigger WFG cycle detection")
	}
	if graph := e.Manager().WaitForGraph(); len(graph) != 0 {
		t.Fatalf("residual deadlock wait graph: %v", graph)
	}
	if held := e.Manager().HeldLocks(); len(held) != 0 {
		t.Fatalf("residual locks held: %v", held)
	}

	// Restart the engine from the same WAL+seed and require an exact state match.
	if err := e.Close(); err != nil {
		t.Fatalf("close live engine: %v", err)
	}
	recovered, err := engine.Open(dir, engine.WithSeed(seed), engine.WithWALSync(false))
	if err != nil {
		t.Fatalf("reopen engine: %v", err)
	}
	defer recovered.Close()
	snap2 := recovered.Snapshot()
	if !reflect.DeepEqual(snap, snap2) {
		t.Fatalf("recovered state diverges from live state\nlive=%v\nrecovered=%v", snap, snap2)
	}
	rec := recovered.LastRecovery()
	if len(rec.Committed) != int(successes.Load()) {
		t.Fatalf("recovery committed txns=%d want %d (swept=%d aborted=%d)",
			len(rec.Committed), successes.Load(), len(rec.Swept), len(rec.Aborted))
	}
	if len(rec.Swept) != 0 {
		t.Fatalf("no unresolved txns expected in clean stress, got %d swept", len(rec.Swept))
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
