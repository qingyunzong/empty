// Command stress runs a high-concurrency upstream-timeout retry workload
// against the persistent exactly-once engine and independently verifies that
// every request ID has exactly one durable WAL record and one live
// materialization.
//
// Example:
//
//	go run ./cmd/stress -workers 64 -ids 2000 -ops 200
package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"time"

	"prescreen.local/ps-4f67a2d7ad/engine"
	"prescreen.local/ps-4f67a2d7ad/wal"
)

func main() {
	dir := flag.String("dir", "", "data directory (default: fresh temp dir under $TMPDIR)")
	workers := flag.Int("workers", 64, "sustained worker goroutines")
	ids := flag.Int("ids", 2000, "number of unique request IDs")
	ops := flag.Int("ops", 200, "operations per sustained worker")
	fanout := flag.Int("fanout", 8, "concurrent retry fanout per hot ID in the burst phase")
	hot := flag.Int("hot", 200, "size of the hot retry set")
	linger := flag.Duration("linger", 2*time.Millisecond, "group-commit max linger")
	batch := flag.Int("batch", 256, "max records per batch")
	keep := flag.Bool("keep", false, "keep the data directory after the run")
	flag.Parse()

	if *ids <= *hot || *hot <= 0 {
		fatalf("-ids must exceed -hot and -hot must be positive")
	}

	dataDir := *dir
	if dataDir == "" {
		d, err := os.MkdirTemp(os.Getenv("TMPDIR"), "doce-stress-*")
		if err != nil {
			fatal(err)
		}
		dataDir = d
		if !*keep {
			defer os.RemoveAll(dataDir)
		}
	}
	if err := os.MkdirAll(dataDir, 0o755); err != nil {
		fatal(err)
	}

	kv := engine.NewKV()
	e, err := engine.Open(context.Background(), engine.Options{
		Dir:          dataDir,
		Materializer: kv,
		TableSize:    *ids + 1024,
		BatchMax:     *batch,
		BatchLinger:  *linger,
		QueueSize:    1 << 14,
	})
	if err != nil {
		fatal(err)
	}

	start := time.Now()
	var calls, timeouts atomic.Int64
	var wg sync.WaitGroup

	idFor := func(i int) string {
		if i < *hot {
			return fmt.Sprintf("hot-%06d", i)
		}
		return fmt.Sprintf("cold-%06d", i-*hot)
	}
	payloadFor := func(id string) []byte {
		return engine.Write{Key: "key-" + id, Value: []byte("stress-value")}.Encode()
	}

	// Phase 1: synchronized retry storm on the hot set.
	for i := 0; i < *hot; i++ {
		id := idFor(i)
		payload := payloadFor(id)
		for j := 0; j < *fanout; j++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				calls.Add(1)
				if _, err := e.Commit(context.Background(), id, payload); err != nil {
					fmt.Fprintln(os.Stderr, "burst commit error:", err)
				}
			}()
		}
	}
	wg.Wait()

	// Phase 2: sustained mixed workload with simulated upstream timeouts.
	for w := 0; w < *workers; w++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			coldSpace := *ids - *hot
			for op := 0; op < *ops; op++ {
				var id string
				if op%3 == 0 {
					id = fmt.Sprintf("hot-%06d", (worker*7+op)%*hot)
				} else {
					id = fmt.Sprintf("cold-%06d", (worker*131+op*17)%coldSpace)
				}
				calls.Add(1)
				ctx, cancel := context.WithTimeout(context.Background(), 5*time.Millisecond)
				_, err := e.Commit(ctx, id, payloadFor(id))
				cancel()
				switch {
				case err == context.DeadlineExceeded:
					timeouts.Add(1)
				case err != nil:
					fmt.Fprintln(os.Stderr, "work commit error:", err)
				}
			}
		}(w)
	}
	wg.Wait()

	// Phase 3: concurrent unbounded drain so every unique ID is committed.
	drainCh := make(chan int, *ids)
	for i := 0; i < *ids; i++ {
		drainCh <- i
	}
	close(drainCh)
	for w := 0; w < 32; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := range drainCh {
				id := idFor(i)
				if _, err := e.Commit(context.Background(), id, payloadFor(id)); err != nil {
					fmt.Fprintln(os.Stderr, "drain commit error:", err)
				}
			}
		}()
	}
	wg.Wait()

	stats := e.Stats()
	if err := e.Close(); err != nil {
		fatal(err)
	}
	elapsed := time.Since(start)

	// Independent verification straight from the durable log.
	recs, err := wal.ScanFile(filepath.Join(dataDir, "wal.log"))
	if err != nil {
		fatalf("scan WAL: %v", err)
	}
	counts := make(map[string]int, len(recs))
	for _, rec := range recs {
		counts[rec.ID]++
	}
	duplicates := 0
	applyViolations := 0
	for id, c := range counts {
		if c != 1 {
			duplicates++
			fmt.Printf("DUPLICATE: %s has %d WAL records\n", id, c)
		}
		if got := kv.ApplyCount(id); got != 1 {
			applyViolations++
			fmt.Printf("APPLY VIOLATION: %s applied %d times\n", id, got)
		}
	}

	fmt.Println("=== stress report ===")
	fmt.Printf("dir=%s\n", dataDir)
	fmt.Printf("elapsed=%s calls=%d simulated_timeouts=%d (%.0f calls/s)\n",
		elapsed, calls.Load(), timeouts.Load(), float64(calls.Load())/elapsed.Seconds())
	fmt.Printf("unique_ids=%d wal_records=%d batches=%d fsyncs=%d max_batch=%d\n",
		*ids, len(recs), stats.Batch.Batches, stats.Batch.Fsyncs, stats.Batch.MaxBatchSize)
	fmt.Printf("coalescing=%.1f records-per-fsync\n", float64(stats.Batch.Records)/float64(max64(stats.Batch.Fsyncs, 1)))
	fmt.Printf("duplicate_ids=%d apply_violations=%d failed_batches=%d materialize_errors=%d\n",
		duplicates, applyViolations, stats.Batch.FailedBatches, stats.MaterializeErrs)

	if len(counts) != *ids || duplicates != 0 || applyViolations != 0 ||
		stats.Batch.FailedBatches != 0 || stats.MaterializeErrs != 0 {
		fmt.Println("STRESS RESULT: FAIL (exactly-once invariant violated)")
		os.Exit(1)
	}
	fmt.Println("STRESS RESULT: PASS (strict exactly-once under timeout retries)")
}

func max64(a, b int64) int64 {
	if a > b {
		return a
	}
	return b
}

func fatal(err error) {
	fmt.Fprintln(os.Stderr, "stress:", err)
	os.Exit(2)
}

func fatalf(format string, args ...any) {
	fmt.Fprintf(os.Stderr, format+"\n", args...)
	os.Exit(2)
}
