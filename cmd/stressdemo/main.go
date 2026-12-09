// Command stressdemo is a runnable walkthrough of the deadlock-aware lock
// manager, the WAL 2PC coordinator with restart sweep, and the sharded engine
// built on top of them. It also serves as a smoke test for the public import
// API.
//
// Run:
//
//	go run ./cmd/stressdemo
//	go run ./cmd/stressdemo -g 16 -i 50
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"math/rand"
	"os"
	"sync"
	"sync/atomic"
	"time"

	"prescreen.local/ps-db91cd2230/engine"
	"prescreen.local/ps-db91cd2230/lock"
	"prescreen.local/ps-db91cd2230/twopc"
)

func main() {
	goroutines := flag.Int("g", 8, "lock stress goroutines")
	iterations := flag.Int("i", 20, "lock stress iterations per goroutine")
	flag.Parse()

	if err := run(*goroutines, *iterations); err != nil {
		fmt.Fprintf(os.Stderr, "stressdemo failed: %v\n", err)
		os.Exit(1)
	}
	fmt.Println("stressdemo: all checks passed")
}

func run(goroutines, iterations int) error {
	if err := demoCanonicalTwoShardCycle(); err != nil {
		return fmt.Errorf("canonical cycle: %w", err)
	}
	if err := demoLockStress(goroutines, iterations); err != nil {
		return fmt.Errorf("lock stress: %w", err)
	}
	if err := demoTwoPCRecoverySweep(); err != nil {
		return fmt.Errorf("2pc recovery: %w", err)
	}
	if err := demoEngineAtomicStress(); err != nil {
		return fmt.Errorf("engine stress: %w", err)
	}
	return nil
}

// demoCanonicalTwoShardCycle reproduces the incident from the spec: two
// coroutines each hold one shard's shared lock and then want the other
// shard's exclusive lock. The WFG detector preempts one victim; the victim
// rolls back and retries successfully.
func demoCanonicalTwoShardCycle() error {
	fmt.Println("[1] canonical two-shard upgrade cycle")
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	mgr := lock.NewManager(lock.WithVictimPolicy(lock.VictimYoungest))
	const shardA, shardB lock.ShardID = "shard-A", "shard-B"
	const txn1, txn2 lock.TxnID = "coro-1", "coro-2"

	readyA := make(chan struct{})
	readyB := make(chan struct{})
	results := make(chan error, 2)
	var wg sync.WaitGroup

	run := func(txn lock.TxnID, home, other lock.ShardID, ready, peerReady chan struct{}) {
		wg.Add(1)
		go func() {
			defer wg.Done()
			if err := mgr.AcquireShared(ctx, txn, home); err != nil {
				results <- err
				return
			}
			close(ready)
			<-peerReady
			err := mgr.AcquireExclusive(ctx, txn, other)
			if errors.Is(err, lock.ErrDeadlock) {
				fmt.Printf("    victim %s preempted: %v\n", txn, err)
				mgr.ReleaseAll(txn) // rollback its shared lock
				if retryErr := mgr.AcquireShared(ctx, txn, home); retryErr == nil {
					err = mgr.AcquireExclusive(ctx, txn, other)
				} else {
					err = retryErr
				}
			}
			mgr.ReleaseAll(txn)
			mgr.Unregister(txn)
			results <- err
		}()
	}
	run(txn1, shardA, shardB, readyA, readyB)
	run(txn2, shardB, shardA, readyB, readyA)
	wg.Wait()
	close(results)

	for err := range results {
		if err != nil {
			return err
		}
	}
	stats := mgr.Stats()
	fmt.Printf("    cycle broken: cycles=%d victims=%d\n", stats.CyclesDetected, stats.VictimsPreempted)
	if stats.CyclesDetected == 0 {
		return errors.New("cycle was not detected")
	}
	if graph := mgr.WaitForGraph(); len(graph) != 0 {
		return fmt.Errorf("wait graph not drained: %v", graph)
	}
	return nil
}

func demoLockStress(goroutines, iterations int) error {
	fmt.Printf("[2] lock upgrade conflict stress: %d goroutines x %d txns\n", goroutines, iterations)
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	mgr := lock.NewManager(lock.WithRandomSeed(1))
	var wg sync.WaitGroup
	var completed atomic.Int64

	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(g + 1)))
			for i := 0; i < iterations; i++ {
				txn := lock.TxnID(fmt.Sprintf("g%d-i%d", g, i))
				if err := runDemoLockTxn(ctx, mgr, txn, 8, rng); err != nil {
					fmt.Fprintf(os.Stderr, "lock txn %s failed: %v\n", txn, err)
					return
				}
				completed.Add(1)
			}
		}(g)
	}
	wg.Wait()
	stats := mgr.Stats()
	fmt.Printf("    completed=%d cycles=%d victims=%d upgrades=%d\n",
		completed.Load(), stats.CyclesDetected, stats.VictimsPreempted, stats.Upgrades)
	if completed.Load() != int64(goroutines*iterations) {
		return fmt.Errorf("completed %d/%d", completed.Load(), goroutines*iterations)
	}
	if stats.CyclesDetected == 0 {
		return errors.New("no cycles detected in stress")
	}
	if len(mgr.WaitForGraph()) != 0 || len(mgr.HeldLocks()) != 0 {
		return errors.New("residual waits or locks after stress")
	}
	return nil
}

func runDemoLockTxn(ctx context.Context, mgr *lock.Manager, txn lock.TxnID, shardCount int, rng *rand.Rand) error {
	k := 2 + rng.Intn(2) // 2..3 shards
	perm := rng.Perm(shardCount)[:k]
	readOrder := make([]lock.ShardID, k)
	writeOrder := make([]lock.ShardID, k)
	for i, idx := range perm {
		readOrder[i] = lock.ShardID(fmt.Sprintf("shard-%d", idx))
		writeOrder[i] = readOrder[i]
	}
	// Independent upgrade order is what creates cross-shard upgrade cycles.
	rng.Shuffle(k, func(i, j int) { writeOrder[i], writeOrder[j] = writeOrder[j], writeOrder[i] })

	for attempt := 0; attempt < 200; attempt++ {
		retry := false
		for _, sid := range readOrder {
			if err := mgr.AcquireShared(ctx, txn, sid); err != nil {
				mgr.ReleaseAll(txn)
				retry = errors.Is(err, lock.ErrDeadlock)
				break
			}
		}
		if !retry {
			for _, sid := range writeOrder {
				if err := mgr.AcquireExclusive(ctx, txn, sid); err != nil {
					mgr.ReleaseAll(txn)
					retry = errors.Is(err, lock.ErrDeadlock)
					break
				}
			}
		}
		if retry {
			time.Sleep(time.Duration(attempt%4) * 50 * time.Microsecond)
			continue
		}
		// Tiny critical-section window to widen the conflict overlap.
		if rng.Intn(3) == 0 {
			time.Sleep(time.Duration(rng.Intn(10)) * time.Microsecond)
		}
		mgr.ReleaseAll(txn)
		mgr.Unregister(txn)
		return nil
	}
	return fmt.Errorf("txn %s exhausted retries", txn)
}

// demoTwoPCRecoverySweep writes one committed and one prepared-only txn, then
// reopens the log and verifies recovery redos the committed one and sweeps the
// in-doubt one with a durable abort decision.
func demoTwoPCRecoverySweep() error {
	fmt.Println("[3] WAL 2PC prepare/commit + restart unresolved-branch sweep")
	dir, err := os.MkdirTemp(os.Getenv("TMPDIR"), "stressdemo-2pc-*")
	if err != nil {
		return err
	}
	defer os.RemoveAll(dir)

	coord, err := twopc.Open(dir)
	if err != nil {
		return err
	}
	committed := &twopc.Txn{ID: "committed-txn", Branches: []twopc.Branch{
		{ID: "shard-0", Ops: mustEncodeOps([]engine.Op{{Key: "a", Delta: 1}})},
	}}
	if err := coord.Prepare(committed); err != nil {
		return err
	}
	if err := coord.Commit("committed-txn"); err != nil {
		return err
	}
	doubt := &twopc.Txn{ID: "in-doubt-txn", Branches: []twopc.Branch{
		{ID: "shard-0", Ops: mustEncodeOps([]engine.Op{{Key: "a", Delta: -99}}), Undo: mustEncodeOps([]engine.Op{{Key: "a", Delta: 99}})},
		{ID: "shard-1", Ops: mustEncodeOps([]engine.Op{{Key: "b", Delta: 99}}), Undo: mustEncodeOps([]engine.Op{{Key: "b", Delta: -99}})},
	}}
	if err := coord.Prepare(doubt); err != nil {
		return err
	}
	if err := coord.Close(); err != nil {
		return err
	}

	reopened, err := twopc.Open(dir)
	if err != nil {
		return err
	}
	defer reopened.Close()
	result, err := reopened.Recover()
	if err != nil {
		return err
	}
	if len(result.Committed) != 1 || result.Committed[0].ID != "committed-txn" {
		return fmt.Errorf("expected 1 committed, got %+v", result.Committed)
	}
	if len(result.Swept) != 1 || result.Swept[0].ID != "in-doubt-txn" {
		return fmt.Errorf("expected 1 swept, got %+v", result.Swept)
	}
	second, err := reopened.Recover()
	if err != nil {
		return err
	}
	if len(second.Swept) != 0 || len(second.Aborted) != 1 {
		return fmt.Errorf("sweep should be idempotent, got swept=%+v aborted=%+v", second.Swept, second.Aborted)
	}
	fmt.Println("    recovery redid committed-txn and swept in-doubt-txn (abort persisted)")
	return nil
}

// demoEngineAtomicStress runs concurrent cross-shard transfers through the
// full engine and verifies conservation plus exact WAL reconstruction.
func demoEngineAtomicStress() error {
	fmt.Println("[4] engine cross-shard transfers + crash-consistent recovery")
	dir, err := os.MkdirTemp(os.Getenv("TMPDIR"), "stressdemo-engine-*")
	if err != nil {
		return err
	}
	defer os.RemoveAll(dir)

	seed := map[lock.ShardID]map[string]int64{}
	for s := 0; s < 4; s++ {
		seed[lock.ShardID(fmt.Sprintf("shard-%d", s))] = map[string]int64{"acct": 1_000_000}
	}
	e, err := engine.Open(dir, engine.WithSeed(seed), engine.WithWALSync(false))
	if err != nil {
		return err
	}
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()

	var wg sync.WaitGroup
	for g := 0; g < 16; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(100 + g)))
			for i := 0; i < 25; i++ {
				s1 := rng.Intn(4)
				s2 := rng.Intn(4)
				for s2 == s1 {
					s2 = rng.Intn(4)
				}
				amount := int64(1 + rng.Intn(50))
				req := engine.Request{Branches: []engine.BranchRequest{
					{Shard: lock.ShardID(fmt.Sprintf("shard-%d", s1)), Key: "acct", Delta: -amount},
					{Shard: lock.ShardID(fmt.Sprintf("shard-%d", s2)), Key: "acct", Delta: +amount},
				}}
				if _, err := e.UpdateWithRetry(ctx, req, 128); err != nil {
					fmt.Fprintf(os.Stderr, "transfer failed: %v\n", err)
					return
				}
			}
		}(g)
	}
	wg.Wait()
	live := e.Snapshot()
	if sum := e.TotalSum(); sum != 4_000_000 {
		return fmt.Errorf("conservation sum=%d", sum)
	}
	if err := e.Close(); err != nil {
		return err
	}
	recovered, err := engine.Open(dir, engine.WithSeed(seed), engine.WithWALSync(false))
	if err != nil {
		return err
	}
	defer recovered.Close()
	if !equalSnapshots(live, recovered.Snapshot()) {
		return errors.New("recovered snapshot differs from live snapshot")
	}
	fmt.Println("    400 transfers conserved sum=4,000,000 and WAL recovery matched")
	return nil
}

func mustEncodeOps(ops []engine.Op) []byte {
	payload, err := engine.EncodeOps(ops)
	if err != nil {
		panic(err)
	}
	return payload
}

func equalSnapshots(a, b map[lock.ShardID]map[string]int64) bool {
	if len(a) != len(b) {
		return false
	}
	for sid, kv := range a {
		bv, ok := b[sid]
		if !ok || len(kv) != len(bv) {
			return false
		}
		for key, value := range kv {
			if bv[key] != value {
				return false
			}
		}
	}
	return true
}
