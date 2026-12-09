package engine

import (
	"context"
	"fmt"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// TestStressTimeoutRetriesExactlyOnce models the production failure mode:
// upstream calls time out and re-send the same request IDs while a group
// commit is still in flight, plus a sustained mixed retry workload. The
// invariant under the race detector is: every request ID has exactly one
// durable record and exactly one live materialization.
func TestStressTimeoutRetriesExactlyOnce(t *testing.T) {
	if testing.Short() {
		t.Skip("skipping sustained stress in -short mode")
	}
	const uniqueIDs = 1200
	const burstIDs = 200
	const burstFanout = 16
	const workers = 32
	const opsPerWorker = 120

	kv := NewKV()
	e := openTestEngine(t, Options{
		Materializer:  kv,
		TableSize:     uniqueIDs + 1024,
		SnapshotEvery: 0,
		BatchMax:      256,
		BatchLinger:   2 * time.Millisecond,
		QueueSize:     16384,
	})

	var timeoutCalls atomic.Int64
	var totalCalls atomic.Int64
	var wg sync.WaitGroup
	errCh := make(chan error, 1024)

	runCommit := func(id string, useTimeout bool) {
		payload := Write{Key: "key-" + id, Value: []byte("stress-value")}.Encode()
		ctx := context.Background()
		if useTimeout {
			var cancel context.CancelFunc
			ctx, cancel = context.WithTimeout(ctx, 2*time.Millisecond)
			defer cancel()
		}
		totalCalls.Add(1)
		r, err := e.Commit(ctx, id, payload)
		if err != nil {
			if useTimeout && isDeadline(err) {
				timeoutCalls.Add(1)
				return
			}
			select {
			case errCh <- fmt.Errorf("commit %s: %w", id, err):
			default:
			}
			return
		}
		if r == nil || r.Seq == 0 {
			select {
			case errCh <- fmt.Errorf("commit %s: nil receipt", id):
			default:
			}
		}
	}

	// Phase 1: synchronized retry storm on a hot set of IDs (all retries at
	// once, as after an upstream timeout burst).
	for i := 0; i < burstIDs; i++ {
		id := fmt.Sprintf("stress-hot-%04d", i)
		for j := 0; j < burstFanout; j++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				runCommit(id, false)
			}()
		}
	}
	wg.Wait()

	// Phase 2: sustained workers mixing fresh IDs and aggressive retries of
	// the hot set, with per-call timeout simulation.
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			for op := 0; op < opsPerWorker; op++ {
				var id string
				// ~35% of calls retry an already-seen hot ID; the rest walk
				// the fresh ID space (with repeats across workers).
				if op%3 == 0 {
					id = fmt.Sprintf("stress-hot-%04d", (worker*7+op)%burstIDs)
				} else {
					id = fmt.Sprintf("stress-cold-%04d", (worker*131+op*17)%(uniqueIDs-burstIDs))
				}
				runCommit(id, true)
				if op%16 == 0 {
					time.Sleep(50 * time.Microsecond)
				}
			}
		}(w)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatal(err)
		}
	}

	// Phase 3: concurrent drain with unbounded contexts so every ID's
	// pipeline completes (and stragglers coalesce onto in-flight flights)
	// while still benefiting from group commit.
	drainCh := make(chan int, uniqueIDs)
	for i := 0; i < uniqueIDs; i++ {
		drainCh <- i
	}
	close(drainCh)
	var drainWg sync.WaitGroup
	drainErrCh := make(chan error, uniqueIDs)
	for w := 0; w < 32; w++ {
		drainWg.Add(1)
		go func() {
			defer drainWg.Done()
			for i := range drainCh {
				id := stressID(i, burstIDs)
				r, err := e.Commit(context.Background(), id,
					Write{Key: "key-" + id, Value: []byte("stress-value")}.Encode())
				if err != nil {
					drainErrCh <- fmt.Errorf("drain %s: %w", id, err)
					return
				}
				if r == nil || r.Seq == 0 {
					drainErrCh <- fmt.Errorf("drain %s returned zero seq", id)
				}
			}
		}()
	}
	drainWg.Wait()
	close(drainErrCh)
	for err := range drainErrCh {
		if err != nil {
			t.Fatal(err)
		}
	}

	counts := walIDCounts(t, e)
	if len(counts) != uniqueIDs {
		t.Fatalf("distinct WAL IDs=%d want %d", len(counts), uniqueIDs)
	}
	dupes := 0
	for id, c := range counts {
		if c != 1 {
			dupes++
			t.Errorf("ID %s committed %d times", id, c)
		}
		if got := kv.ApplyCount(id); got != 1 {
			t.Errorf("ID %s live Apply=%d want 1", id, got)
		}
	}
	if dupes > 0 {
		t.Fatalf("%d request IDs were committed more than once", dupes)
	}
	if kv.Len() != uniqueIDs {
		t.Fatalf("materialized keys=%d want %d", kv.Len(), uniqueIDs)
	}

	stats := e.Stats()
	t.Logf("stress done: calls=%d simulated-timeouts=%d unique=%d batches=%d fsyncs=%d maxBatch=%d applyErrs=%d",
		totalCalls.Load(), timeoutCalls.Load(), len(counts),
		stats.Batch.Batches, stats.Batch.Fsyncs, stats.Batch.MaxBatchSize, stats.MaterializeErrs)
	if stats.MaterializeErrs != 0 {
		t.Fatalf("materializer errors=%d", stats.MaterializeErrs)
	}
	if stats.Batch.FailedBatches != 0 {
		t.Fatalf("failed batches=%d", stats.Batch.FailedBatches)
	}
}

func stressID(i, burstIDs int) string {
	if i < burstIDs {
		return fmt.Sprintf("stress-hot-%04d", i)
	}
	return fmt.Sprintf("stress-cold-%04d", i-burstIDs)
}

func isDeadline(err error) bool {
	return err == context.DeadlineExceeded
}

// BenchmarkEngineCommitUnique measures the per-commit cost with one unique ID
// per operation (no dedup hit). The batch linger is set to zero-ish via a
// negative? We use 1us linger so each benchmark iteration still batches with
// any concurrent... Benchmark runs serial by default; each commit waits for
// its own fsync, so the number reflects group-commit + WAL + index cost.
func BenchmarkEngineCommitUnique(b *testing.B) {
	dir := b.TempDir()
	e, err := Open(context.Background(), Options{
		Dir:         dir,
		TableSize:   1_000_000,
		BatchLinger: time.Microsecond,
		BatchMax:    256,
		QueueSize:   16384,
	})
	if err != nil {
		b.Fatal(err)
	}
	defer e.Close()

	payload := Write{Key: "bench", Value: make([]byte, 64)}.Encode()
	var counter atomic.Uint64
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		for pb.Next() {
			id := fmt.Sprintf("bench-%012d", counter.Add(1))
			if _, err := e.Commit(context.Background(), id, payload); err != nil {
				b.Fatal(err)
			}
		}
	})
	b.StopTimer()
	b.ReportMetric(float64(counter.Load())/b.Elapsed().Seconds(), "commits/s")
}

// BenchmarkDedupRetryHit measures the idempotent retry fast path after the
// first commit.
func BenchmarkEngineRetryHit(b *testing.B) {
	dir := b.TempDir()
	e, err := Open(context.Background(), Options{Dir: dir, TableSize: 1_000_000})
	if err != nil {
		b.Fatal(err)
	}
	defer e.Close()
	payload := []byte("payload")
	const id = "stable-request-id"
	if _, err := e.Commit(context.Background(), id, payload); err != nil {
		b.Fatal(err)
	}
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		for pb.Next() {
			if _, err := e.Commit(context.Background(), id, payload); err != nil {
				b.Fatal(err)
			}
		}
	})
}
