package wal

import (
	"context"
	"fmt"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

func newTestBarrier(t *testing.T, cfg BatchConfig) (*GroupCommit, *Log) {
	t.Helper()
	lg, err := Open(Options{Path: filepath.Join(t.TempDir(), "wal.log")})
	if err != nil {
		t.Fatal(err)
	}
	gc := NewGroupCommit(lg, cfg)
	t.Cleanup(func() {
		_ = gc.Close(context.Background())
		_ = lg.Close()
	})
	return gc, lg
}

func TestGroupCommitCoalescesIntoBatches(t *testing.T) {
	gc, _ := newTestBarrier(t, BatchConfig{MaxBatch: 16, MaxLinger: 20 * time.Millisecond, QueueSize: 1024})

	const n = 50
	tickets := make([]*Ticket, n)
	for i := 0; i < n; i++ {
		tk, err := gc.Submit(context.Background(), Record{ID: fmt.Sprintf("id-%03d", i), Payload: []byte("x")})
		if err != nil {
			t.Fatalf("submit %d: %v", i, err)
		}
		tickets[i] = tk
	}

	seqs := make(map[uint64]string, n)
	for i, tk := range tickets {
		res, err := tk.Wait()
		if err != nil {
			t.Fatalf("ticket %d: %v", i, err)
		}
		if res.Seq != uint64(i+1) {
			t.Fatalf("ticket %d seq=%d want %d", i, res.Seq, i+1)
		}
		seqs[res.Seq] = fmt.Sprintf("id-%03d", i)
	}

	m := gc.Metrics().Snapshot()
	if m.Records != n || m.Submitted != n {
		t.Fatalf("metrics records=%d submitted=%d", m.Records, m.Submitted)
	}
	// All 50 jobs were already queued before the committer drained; with
	// MaxBatch=16 the deterministic grouping is 16+16+16+2.
	if m.Batches != 4 || m.Fsyncs != 4 {
		t.Fatalf("batches=%d fsyncs=%d want 4/4 (coalescing failed)", m.Batches, m.Fsyncs)
	}
	if m.MaxBatchSize != 16 {
		t.Fatalf("maxBatchSize=%d want 16", m.MaxBatchSize)
	}
	if m.FailedBatches != 0 {
		t.Fatalf("failed batches=%d", m.FailedBatches)
	}

	if err := gc.Flush(context.Background()); err != nil {
		t.Fatalf("flush: %v", err)
	}
}

func TestGroupCommitFlushBarrierOrdering(t *testing.T) {
	gc, lg := newTestBarrier(t, BatchConfig{MaxBatch: 8, MaxLinger: 50 * time.Millisecond})
	ctx := context.Background()

	submitRange := func(prefix string, from, to int) {
		var wg sync.WaitGroup
		for i := from; i < to; i++ {
			wg.Add(1)
			go func(i int) {
				defer wg.Done()
				tk, err := gc.Submit(ctx, Record{ID: fmt.Sprintf("%s-%d", prefix, i), Payload: []byte(prefix)})
				if err != nil {
					t.Errorf("submit: %v", err)
					return
				}
				if _, err := tk.Wait(); err != nil {
					t.Errorf("wait: %v", err)
				}
			}(i)
		}
		wg.Wait()
	}

	submitRange("a", 0, 10)
	if err := gc.Flush(ctx); err != nil {
		t.Fatal(err)
	}
	submitRange("b", 0, 10)
	if err := gc.Flush(ctx); err != nil {
		t.Fatal(err)
	}

	records, err := ScanFile(lg.Path())
	if err != nil {
		t.Fatalf("scan: %v", err)
	}
	if len(records) != 20 {
		t.Fatalf("records=%d want 20", len(records))
	}
	for i, rec := range records {
		if rec.Seq != uint64(i+1) {
			t.Fatalf("seq order broken at %d: %d", i, rec.Seq)
		}
	}
	// Barrier must be durable: every frame is present and contiguous.
	for i := 1; i < len(records); i++ {
		if records[i].Offset != records[i-1].EndOffset {
			t.Fatalf("non-contiguous frames at %d", i)
		}
	}
}

func TestGroupCommitConcurrentSubmitters(t *testing.T) {
	gc, _ := newTestBarrier(t, BatchConfig{MaxBatch: 64, MaxLinger: time.Millisecond, QueueSize: 8192})
	const goroutines = 64
	const perG = 50
	var wg sync.WaitGroup
	errCh := make(chan error, goroutines*perG)
	seqMu := sync.Mutex{}
	seqs := make(map[uint64]struct{}, goroutines*perG)
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < perG; i++ {
				id := fmt.Sprintf("g%d-i%d", g, i)
				tk, err := gc.Submit(context.Background(), Record{ID: id, Payload: []byte(id)})
				if err != nil {
					errCh <- err
					return
				}
				res, err := tk.Wait()
				if err != nil {
					errCh <- err
					return
				}
				seqMu.Lock()
				if _, dup := seqs[res.Seq]; dup {
					errCh <- fmt.Errorf("duplicate seq %d", res.Seq)
				}
				seqs[res.Seq] = struct{}{}
				seqMu.Unlock()
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatal(err)
		}
	}
	if len(seqs) != goroutines*perG {
		t.Fatalf("unique seqs=%d want %d", len(seqs), goroutines*perG)
	}
	m := gc.Metrics().Snapshot()
	if m.Records != goroutines*perG || m.FailedBatches != 0 {
		t.Fatalf("metrics=%+v", m)
	}
	if m.Fsyncs >= int64(goroutines*perG) {
		t.Fatalf("expected coalescing: fsyncs=%d records=%d", m.Fsyncs, goroutines*perG)
	}
}

func TestGroupCommitSubmitAfterClose(t *testing.T) {
	lg, err := Open(Options{Path: filepath.Join(t.TempDir(), "wal.log")})
	if err != nil {
		t.Fatal(err)
	}
	gc := NewGroupCommit(lg, BatchConfig{})
	if err := gc.Close(context.Background()); err != nil {
		t.Fatal(err)
	}
	if _, err := gc.Submit(context.Background(), Record{ID: "x"}); err != ErrClosed {
		t.Fatalf("submit after close err=%v want ErrClosed", err)
	}
	_ = lg.Close()
}

func TestGroupCommitFlushContextCancelDoesNotLeak(t *testing.T) {
	gc, _ := newTestBarrier(t, BatchConfig{MaxLinger: 100 * time.Millisecond})
	ctx, cancel := context.WithTimeout(context.Background(), time.Millisecond)
	defer cancel()
	if err := gc.Flush(ctx); err == nil {
		// A marker can race through an empty queue and succeed; that is fine.
		t.Log("flush completed before timeout")
	}
	// Barrier remains usable after a cancelled wait (the ack channel is
	// buffered and the committer still processes the marker).
	if err := gc.Flush(context.Background()); err != nil {
		t.Fatalf("flush after cancelled flush: %v", err)
	}
}
