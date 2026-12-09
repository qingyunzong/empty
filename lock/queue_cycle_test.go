package lock_test

import (
	"context"
	"errors"
	"testing"
	"time"

	"prescreen.local/ps-db91cd2230/lock"
)

func containsTxn(xs []lock.TxnID, target lock.TxnID) bool {
	for _, x := range xs {
		if x == target {
			return true
		}
	}
	return false
}

// TestFIFOQueueHeadDependencyCycle is the regression test for the queue
// head-of-line dependency that holder-only WFG edges miss. A compatible shared
// request queued behind an exclusive waiter closes a cycle through queue
// precedence; the augmented WFG must detect it and preempt the youngest victim.
func TestFIFOQueueHeadDependencyCycle(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	mgr := lock.NewManager(lock.WithVictimPolicy(lock.VictimYoungest))

	const (
		queueShard lock.ShardID = "queue-shard"
		xShard     lock.ShardID = "x-shard"
		txTa       lock.TxnID   = "ta"
		txTb       lock.TxnID   = "tb"
		txTc       lock.TxnID   = "tc"
	)

	taReady := make(chan struct{})
	goTaUpgrade := make(chan struct{})
	results := make(chan error, 3)

	// Ta holds shared locks on both shards, then upgrades X on the go signal.
	go func() {
		if err := mgr.AcquireShared(ctx, txTa, queueShard); err != nil {
			results <- err
			return
		}
		if err := mgr.AcquireShared(ctx, txTa, xShard); err != nil {
			results <- err
			return
		}
		close(taReady)
		<-goTaUpgrade
		err := mgr.AcquireExclusive(ctx, txTa, xShard)
		mgr.ReleaseAll(txTa)
		mgr.Unregister(txTa)
		results <- err
	}()
	<-taReady

	// Tb queues an exclusive request on queueShard behind Ta's shared hold.
	go func() {
		err := mgr.AcquireExclusive(ctx, txTb, queueShard)
		mgr.ReleaseAll(txTb)
		mgr.Unregister(txTb)
		results <- err
	}()
	waitForCondition(t, time.Second, func() bool {
		graph := mgr.WaitForGraph()
		return len(graph) == 1 && containsTxn(graph[txTb], txTa)
	}, "Tb registered waiting on Ta")

	// Tc takes S(X) alongside Ta, then queues a compatible shared request on
	// queueShard behind Tb's exclusive head.
	tcReady := make(chan struct{})
	go func() {
		if err := mgr.AcquireShared(ctx, txTc, xShard); err != nil {
			results <- err
			return
		}
		close(tcReady)
		err := mgr.AcquireShared(ctx, txTc, queueShard)
		mgr.ReleaseAll(txTc)
		mgr.Unregister(txTc)
		results <- err
	}()
	<-tcReady
	waitForCondition(t, time.Second, func() bool {
		graph := mgr.WaitForGraph()
		return len(graph) == 2 && len(graph[txTc]) > 0
	}, "Tc registered behind the queue head")

	// Trigger Ta's upgrade; the augmented graph now contains
	// Ta -> Tc (holder), Tc -> Tb (queue head), Tb -> Ta (holder).
	close(goTaUpgrade)

	successes, deadlocks := 0, 0
	for i := 0; i < 3; i++ {
		select {
		case err := <-results:
			switch {
			case err == nil:
				successes++
			case errors.Is(err, lock.ErrDeadlock):
				deadlocks++
				var derr *lock.DeadlockError
				if !errors.As(err, &derr) {
					t.Fatalf("expected *DeadlockError, got %T", err)
				}
				if derr.Victim != txTc {
					t.Fatalf("expected youngest victim %s, got %s (cycle=%v)", txTc, derr.Victim, derr.Cycle)
				}
			default:
				t.Fatalf("unexpected result: %v", err)
			}
		case <-time.After(5 * time.Second):
			t.Fatalf("queue cycle did not resolve: graph=%v stats=%+v", mgr.WaitForGraph(), mgr.Stats())
		}
	}
	if successes != 2 || deadlocks != 1 {
		t.Fatalf("expected 2 successes and 1 preemption, got success=%d deadlock=%d", successes, deadlocks)
	}
	if graph := mgr.WaitForGraph(); len(graph) != 0 {
		t.Fatalf("wait graph not drained: %v", graph)
	}
}
