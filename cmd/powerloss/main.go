// Command powerloss verifies the restart/power-loss replay guarantees end to
// end:
//
//  1. write N requests with concurrent timeout-style retries and close cleanly
//     (snapshot + WAL are durable);
//  2. inject a torn frame and a CRC-bad frame at the WAL tail (simulating a
//     power loss mid-batch);
//  3. reopen: recovery truncates the tail, snapshot+tail rebuild the index,
//     every original ID retries to its original receipt, the torn ID commits
//     exactly once;
//  4. close and reopen again to prove snapshot stability across another
//     restart.
//
// Exit code is non-zero if any exactly-once invariant is violated.
package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"time"

	"prescreen.local/ps-4f67a2d7ad/engine"
	"prescreen.local/ps-4f67a2d7ad/wal"
)

func main() {
	dir := flag.String("dir", "", "data directory (default: fresh temp dir under $TMPDIR)")
	ids := flag.Int("ids", 300, "number of acknowledged requests before power loss")
	fanout := flag.Int("fanout", 8, "retry fanout per ID during verification")
	keep := flag.Bool("keep", false, "keep the data directory")
	flag.Parse()

	dataDir := *dir
	if dataDir == "" {
		d, err := os.MkdirTemp(os.Getenv("TMPDIR"), "doce-powerloss-*")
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
	ctx := context.Background()

	// Phase 1: produce a durable committed prefix with heavy retries.
	kv1 := engine.NewKV()
	e1, err := engine.Open(ctx, engine.Options{
		Dir: dataDir, Materializer: kv1, TableSize: *ids + 16,
		BatchLinger: time.Millisecond,
	})
	if err != nil {
		fatal(err)
	}
	original := make(map[string]*engine.CommitResult, *ids)
	var wg sync.WaitGroup
	for i := 0; i < *ids; i++ {
		id := fmt.Sprintf("pl-%04d", i)
		payload := engine.Write{Key: "key-" + id, Value: []byte("power")}.Encode()
		r, err := e1.Commit(ctx, id, payload)
		if err != nil {
			fatalf("phase1 commit %s: %v", id, err)
		}
		original[id] = r
		for j := 0; j < 4; j++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				if _, err := e1.Commit(ctx, id, payload); err != nil {
					fmt.Fprintln(os.Stderr, "phase1 retry:", err)
				}
			}()
		}
	}
	wg.Wait()
	if err := e1.Close(); err != nil {
		fatal(err)
	}
	fmt.Printf("phase1: committed %d unique requests with retries into %s\n", *ids, dataDir)

	// Phase 2: inject power-loss damage at the WAL tail.
	if err := injectTornTail(filepath.Join(dataDir, "wal.log")); err != nil {
		fatalf("inject damage: %v", err)
	}
	fmt.Println("phase2: injected torn frame + CRC-bad frame at WAL tail")

	// Phase 3: reopen and verify recovery + retry dedup + torn recovery.
	kv2 := engine.NewKV()
	e2, err := engine.Open(ctx, engine.Options{
		Dir: dataDir, Materializer: kv2, TableSize: *ids + 16,
		BatchLinger: time.Millisecond,
	})
	if err != nil {
		fatalf("phase3 reopen: %v", err)
	}
	info := e2.RebuildInfo()
	if !info.TornTailDetected || info.RestoredEntries != *ids {
		fatalf("phase3 rebuild unexpected: %+v", info)
	}

	var verifyWg sync.WaitGroup
	errCh := make(chan error, (*ids+1)**fanout)
	for i := 0; i < *ids; i++ {
		id := fmt.Sprintf("pl-%04d", i)
		payload := engine.Write{Key: "key-" + id, Value: []byte("power")}.Encode()
		for j := 0; j < *fanout; j++ {
			verifyWg.Add(1)
			go func(id string, payload []byte, want *engine.CommitResult) {
				defer verifyWg.Done()
				r, err := e2.Commit(ctx, id, payload)
				if err != nil {
					errCh <- err
					return
				}
				if r.Seq != want.Seq || r.Offset != want.Offset {
					errCh <- fmt.Errorf("phase3 %s receipt changed: %+v vs %+v", id, r, want)
				}
			}(id, payload, original[id])
		}
	}
	verifyWg.Wait()
	close(errCh)
	for err := range errCh {
		fatal(err)
	}

	tornID := "pl-torn-request"
	tornPayload := engine.Write{Key: "key-torn", Value: []byte("healed")}.Encode()
	tornR, err := e2.Commit(ctx, tornID, tornPayload)
	if err != nil {
		fatalf("phase3 torn commit: %v", err)
	}
	if tornR.Seq != uint64(*ids)+1 {
		fatalf("torn id seq=%d want %d", tornR.Seq, *ids+1)
	}
	for i := 0; i < *fanout; i++ {
		r, err := e2.Commit(ctx, tornID, tornPayload)
		if err != nil {
			fatal(err)
		}
		if r.Seq != tornR.Seq {
			fatalf("torn retry seq diverged: %d vs %d", r.Seq, tornR.Seq)
		}
	}
	if err := e2.Close(); err != nil {
		fatal(err)
	}
	fmt.Printf("phase3: recovery rebuilt %d entries (truncated %d torn bytes); all retries deduped; torn ID committed as seq %d\n",
		info.RestoredEntries, info.TornTailBytes, tornR.Seq)

	// Phase 4: another clean restart must preserve the complete window.
	kv3 := engine.NewKV()
	e3, err := engine.Open(ctx, engine.Options{
		Dir: dataDir, Materializer: kv3, TableSize: *ids + 16,
		BatchLinger: time.Millisecond,
	})
	if err != nil {
		fatalf("phase4 reopen: %v", err)
	}
	defer e3.Close()
	allIDs := make([]string, 0, *ids+1)
	for i := 0; i < *ids; i++ {
		allIDs = append(allIDs, fmt.Sprintf("pl-%04d", i))
	}
	allIDs = append(allIDs, tornID)
	for _, id := range allIDs {
		payload := engine.Write{Key: "key-" + id, Value: []byte("power")}.Encode()
		if id == tornID {
			payload = tornPayload
		}
		r, err := e3.Commit(ctx, id, payload)
		if err != nil {
			fatalf("phase4 retry %s: %v", id, err)
		}
		want := original[id]
		if id == tornID {
			want = tornR
		}
		if r.Seq != want.Seq {
			fatalf("phase4 %s seq=%d want %d", id, r.Seq, want.Seq)
		}
	}

	recs, err := wal.ScanFile(filepath.Join(dataDir, "wal.log"))
	if err != nil {
		fatal(err)
	}
	counts := make(map[string]int, len(recs))
	for _, rec := range recs {
		counts[rec.ID]++
	}
	if len(counts) != *ids+1 {
		fatalf("final unique IDs=%d want %d (records=%d)", len(counts), *ids+1, len(recs))
	}
	for id, c := range counts {
		if c != 1 {
			fatalf("final invariant violated: %s has %d records", id, c)
		}
	}
	if kv3.Len() != *ids+1 {
		fatalf("final materialized keys=%d want %d", kv3.Len(), *ids+1)
	}
	fmt.Printf("phase4: second restart preserved %d unique IDs, each with exactly one record and one materialization\n", *ids+1)
	fmt.Println("POWER-LOSS RESULT: PASS (exactly-once across torn write and restart replay)")
}

// injectTornTail appends a half frame plus a CRC-bad full frame.
func injectTornTail(path string) error {
	torn, err := wal.EncodeFrame(&wal.Record{Seq: 10_001, Type: wal.TypeCommit, ID: "pl-torn-request", Payload: []byte("partial"), Ts: 1})
	if err != nil {
		return err
	}
	bad, err := wal.EncodeFrame(&wal.Record{Seq: 10_002, Type: wal.TypeCommit, ID: "pl-badcrc", Payload: []byte("x"), Ts: 2})
	if err != nil {
		return err
	}
	bad[35] ^= 0xFF
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		return err
	}
	defer f.Close()
	if _, err := f.Write(torn[:len(torn)/2]); err != nil {
		return err
	}
	if _, err := f.Write(bad); err != nil {
		return err
	}
	return f.Sync()
}

func fatal(err error) {
	fmt.Fprintln(os.Stderr, "powerloss:", err)
	os.Exit(2)
}

func fatalf(format string, args ...any) {
	fmt.Fprintf(os.Stderr, format+"\n", args...)
	os.Exit(2)
}
