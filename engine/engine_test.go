package engine

import (
	"context"
	"fmt"
	"os"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-4f67a2d7ad/wal"
)

const testBatchLinger = 2 * time.Millisecond

func openTestEngine(t *testing.T, opts Options) *Engine {
	t.Helper()
	if opts.Dir == "" {
		opts.Dir = t.TempDir()
	}
	if opts.BatchLinger == 0 {
		opts.BatchLinger = testBatchLinger
	}
	e, err := Open(context.Background(), opts)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = e.Close() })
	return e
}

func commitWrite(t *testing.T, e *Engine, id, key, value string) *CommitResult {
	t.Helper()
	payload := Write{Key: key, Value: []byte(value)}.Encode()
	r, err := e.Commit(context.Background(), id, payload)
	if err != nil {
		t.Fatalf("Commit(%s): %v", id, err)
	}
	return r
}

func walIDCounts(t *testing.T, e *Engine) map[string]int {
	t.Helper()
	recs, err := e.VerifyWAL()
	if err != nil {
		t.Fatalf("VerifyWAL: %v", err)
	}
	counts := make(map[string]int, len(recs))
	for _, rec := range recs {
		counts[rec.ID]++
	}
	return counts
}

func TestEngineCommitValidation(t *testing.T) {
	e := openTestEngine(t, Options{})
	if _, err := e.Commit(context.Background(), "", []byte("x")); err == nil {
		t.Fatal("empty id must fail")
	}
	if err := e.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := e.Commit(context.Background(), "x", []byte("y")); err != ErrClosed {
		t.Fatalf("commit after close err=%v want ErrClosed", err)
	}
}

func TestEngineSequentialRetriesReturnSameReceipt(t *testing.T) {
	kv := NewKV()
	e := openTestEngine(t, Options{Materializer: kv, TableSize: 1000})
	const n = 100
	receipts := make(map[string]*CommitResult, n)
	for i := 0; i < n; i++ {
		id := fmt.Sprintf("seq-%04d", i)
		r1 := commitWrite(t, e, id, "key-"+id, "v1")
		receipts[id] = r1
		for attempt := 0; attempt < 5; attempt++ {
			r2 := commitWrite(t, e, id, "key-"+id, "v1")
			if r2.Seq != r1.Seq || r2.Offset != r1.Offset || r2.ID != id {
				t.Fatalf("retry %s returned %+v, original %+v", id, r2, r1)
			}
		}
	}
	counts := walIDCounts(t, e)
	if len(counts) != n {
		t.Fatalf("distinct WAL ids=%d want %d (counts=%v)", len(counts), n, counts)
	}
	for id, c := range counts {
		if c != 1 {
			t.Fatalf("id %s has %d WAL records", id, c)
		}
		if got := kv.ApplyCount(id); got != 1 {
			t.Fatalf("live Apply(%s)=%d want 1", id, got)
		}
	}
	if kv.Len() != n {
		t.Fatalf("KV keys=%d want %d", kv.Len(), n)
	}
	got, ok := kv.Get("key-seq-0000")
	if !ok || string(got) != "v1" {
		t.Fatalf("KV value wrong: %q ok=%v", got, ok)
	}
}

func TestEngineConcurrentSameIDFanoutExactlyOnce(t *testing.T) {
	kv := NewKV()
	e := openTestEngine(t, Options{Materializer: kv, TableSize: 10000, BatchLinger: 5 * time.Millisecond})
	const ids = 200
	const fanout = 16

	var wg sync.WaitGroup
	var resMu sync.Mutex
	first := make(map[string]*CommitResult, ids)
	errCh := make(chan error, ids*fanout)

	for i := 0; i < ids; i++ {
		id := fmt.Sprintf("hot-%03d", i)
		payload := Write{Key: "key-" + id, Value: []byte("same-value")}.Encode()
		for j := 0; j < fanout; j++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				r, err := e.Commit(context.Background(), id, payload)
				if err != nil {
					errCh <- err
					return
				}
				resMu.Lock()
				prev, exists := first[id]
				if !exists {
					first[id] = r
				} else if prev.Seq != r.Seq || prev.Offset != r.Offset {
					errCh <- fmt.Errorf("id %s divergent receipts: %+v vs %+v", id, prev, r)
				}
				resMu.Unlock()
			}()
		}
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatal(err)
		}
	}

	counts := walIDCounts(t, e)
	if len(counts) != ids {
		t.Fatalf("distinct WAL ids=%d want %d", len(counts), ids)
	}
	for id, c := range counts {
		if c != 1 {
			t.Fatalf("hot id %s recorded %d times", id, c)
		}
		if got := kv.ApplyCount(id); got != 1 {
			t.Fatalf("Apply(%s)=%d want exactly 1", id, got)
		}
	}
	if kv.Len() != ids {
		t.Fatalf("KV keys=%d want %d", kv.Len(), ids)
	}
	stats := e.Stats()
	if stats.Batch.Records != ids {
		t.Fatalf("barrier records=%d want %d", stats.Batch.Records, ids)
	}
	t.Logf("fanout workload: %d calls coalesced into %d batches / %d fsyncs (max batch %d)",
		ids*fanout, stats.Batch.Batches, stats.Batch.Fsyncs, stats.Batch.MaxBatchSize)
}

func TestEngineRestartRetainsDedupMemory(t *testing.T) {
	dir := t.TempDir()
	const n = 300

	kv1 := NewKV()
	e1 := openTestEngine(t, Options{Dir: dir, Materializer: kv1, TableSize: 10000})
	old := make(map[string]*CommitResult, n)
	for i := 0; i < n; i++ {
		id := fmt.Sprintf("restart-%04d", i)
		old[id] = commitWrite(t, e1, id, "key-"+id, "value")
	}
	if err := e1.Close(); err != nil {
		t.Fatalf("close e1: %v", err)
	}

	// New process incarnation: fresh materialized view rebuilt from the log.
	kv2 := NewKV()
	e2, err := Open(context.Background(), Options{Dir: dir, Materializer: kv2, TableSize: 10000})
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	t.Cleanup(func() { _ = e2.Close() })
	info := e2.RebuildInfo()
	if !info.SnapshotLoaded || info.SnapshotEntries != n || info.TailRecords != 0 {
		t.Fatalf("rebuild info = %+v", info)
	}
	if info.RestoredEntries != n {
		t.Fatalf("restored entries=%d want %d", info.RestoredEntries, n)
	}

	// Upstream re-sends every request after the restart (responses were lost).
	var wg sync.WaitGroup
	errCh := make(chan error, n*8)
	for i := 0; i < n; i++ {
		id := fmt.Sprintf("restart-%04d", i)
		payload := Write{Key: "key-" + id, Value: []byte("value")}.Encode()
		for j := 0; j < 8; j++ {
			wg.Add(1)
			go func(id string, payload []byte) {
				defer wg.Done()
				r, err := e2.Commit(context.Background(), id, payload)
				if err != nil {
					errCh <- err
					return
				}
				if r.Seq != old[id].Seq || r.Offset != old[id].Offset {
					errCh <- fmt.Errorf("post-restart retry %s got %+v want %+v", id, r, old[id])
				}
			}(id, payload)
		}
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Fatal(err)
		}
	}

	counts := walIDCounts(t, e2)
	if len(counts) != n {
		t.Fatalf("after restart retries WAL ids=%d want %d", len(counts), n)
	}
	for id, c := range counts {
		if c != 1 {
			t.Fatalf("id %s duplicated after restart: %d records", id, c)
		}
		if got := kv2.ApplyCount(id); got != 1 {
			t.Fatalf("rebuilt KV Apply(%s)=%d want replay-once=1", id, got)
		}
	}
	if kv2.Len() != n {
		t.Fatalf("rebuilt KV keys=%d want %d", kv2.Len(), n)
	}
}

func TestEngineFastRebuildSnapshotPlusTailAndCorruptFallback(t *testing.T) {
	dir := t.TempDir()
	opts := Options{Dir: dir, TableSize: 100000, SnapshotEvery: 100, SkipSnapshotOnClose: true, BatchLinger: time.Millisecond}

	e1 := openTestEngine(t, opts)
	for i := 0; i < 250; i++ {
		id := fmt.Sprintf("rb-%04d", i)
		commitWrite(t, e1, id, "key-"+id, "v")
	}
	if err := e1.Close(); err != nil {
		t.Fatal(err)
	}

	e2, err := Open(context.Background(), opts)
	if err != nil {
		t.Fatal(err)
	}
	info2 := e2.RebuildInfo()
	if !info2.SnapshotLoaded || info2.SnapshotEntries != 200 || info2.SnapshotSeq != 200 || info2.TailRecords != 50 {
		t.Fatalf("e2 rebuild = %+v", info2)
	}
	if info2.RestoredEntries != 250 {
		t.Fatalf("e2 restored=%d", info2.RestoredEntries)
	}
	for i := 250; i < 280; i++ {
		id := fmt.Sprintf("rb-%04d", i)
		commitWrite(t, e2, id, "key-"+id, "v")
	}
	if err := e2.Close(); err != nil {
		t.Fatal(err)
	}

	// The periodic snapshot still covers seq 200; 80 tail records must replay.
	e3, err := Open(context.Background(), opts)
	if err != nil {
		t.Fatal(err)
	}
	info3 := e3.RebuildInfo()
	if !info3.SnapshotLoaded || info3.SnapshotSeq != 200 || info3.TailRecords != 80 || info3.RestoredEntries != 280 {
		t.Fatalf("e3 rebuild = %+v", info3)
	}
	for i := 0; i < 280; i++ {
		id := fmt.Sprintf("rb-%04d", i)
		r, err := e3.Commit(context.Background(), id, Write{Key: "key-" + id, Value: []byte("v")}.Encode())
		if err != nil {
			t.Fatalf("retry %s: %v", id, err)
		}
		if r.Seq != uint64(i+1) {
			t.Fatalf("%s seq=%d want %d (receipt not rebuilt)", id, r.Seq, i+1)
		}
	}
	if err := e3.Close(); err != nil {
		t.Fatal(err)
	}

	// Damage the snapshot: Open must fall back to a full WAL scan.
	snapPath := e3.SnapshotPath()
	raw, err := os.ReadFile(snapPath)
	if err != nil {
		t.Fatal(err)
	}
	raw[14] ^= 0xFF
	if err := os.WriteFile(snapPath, raw, 0o644); err != nil {
		t.Fatal(err)
	}
	e4, err := Open(context.Background(), Options{Dir: dir, TableSize: 100000, BatchLinger: time.Millisecond})
	if err != nil {
		t.Fatalf("reopen with corrupt snapshot: %v", err)
	}
	t.Cleanup(func() { _ = e4.Close() })
	info4 := e4.RebuildInfo()
	if info4.SnapshotLoaded || !info4.SnapshotCorrupt || info4.TailRecords != 280 || info4.RestoredEntries != 280 {
		t.Fatalf("e4 fallback rebuild = %+v", info4)
	}
	counts := walIDCounts(t, e4)
	if len(counts) != 280 {
		t.Fatalf("fallback WAL ids=%d want 280", len(counts))
	}
}

func TestEngineFlushBarrierDurability(t *testing.T) {
	e := openTestEngine(t, Options{BatchLinger: 50 * time.Millisecond})
	for i := 0; i < 20; i++ {
		commitWrite(t, e, fmt.Sprintf("flush-%d", i), "k", "v")
	}
	if err := e.Flush(context.Background()); err != nil {
		t.Fatal(err)
	}
	recs, err := wal.ScanFile(e.WALPath())
	if err != nil {
		t.Fatal(err)
	}
	if len(recs) != 20 {
		t.Fatalf("after Flush records=%d want 20", len(recs))
	}
}
