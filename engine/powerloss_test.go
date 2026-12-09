package engine

import (
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-4f67a2d7ad/wal"
)

// TestPowerLossTornTail simulates power loss mid-batch: a partial frame and a
// CRC-corrupt frame are appended after the durable prefix. Recovery must
// truncate the tail, rebuild the 100 committed IDs, allow the torn ID to be
// committed once, and keep every ID at exactly one record across retries.
func TestPowerLossTornTailReplay(t *testing.T) {
	dir := t.TempDir()
	const n = 100

	kv1 := NewKV()
	e1 := openTestEngine(t, Options{
		Dir:           dir,
		Materializer:  kv1,
		TableSize:     10000,
		SnapshotEvery: 0,
		BatchLinger:   time.Millisecond,
	})
	old := make(map[string]*CommitResult, n)
	for i := 0; i < n; i++ {
		id := fmt.Sprintf("pl-%04d", i)
		old[id] = commitWrite(t, e1, id, "key-"+id, "power")
	}
	if err := e1.Close(); err != nil {
		t.Fatal(err)
	}

	// Inject a torn (half) frame for an in-flight request, followed by a
	// full frame whose CRC is invalid (another partially-written batch).
	torn, err := wal.EncodeFrame(&wal.Record{Seq: 101, Type: wal.TypeCommit, ID: "pl-torn-request", Payload: []byte("partial"), Ts: 1})
	if err != nil {
		t.Fatal(err)
	}
	badCRC, err := wal.EncodeFrame(&wal.Record{Seq: 102, Type: wal.TypeCommit, ID: "pl-badcrc", Payload: []byte("x"), Ts: 2})
	if err != nil {
		t.Fatal(err)
	}
	badCRC[35] ^= 0xFF

	walPath := filepath.Join(dir, "wal.log")
	f, err := os.OpenFile(walPath, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write(torn[:len(torn)/2]); err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write(badCRC); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	kv2 := NewKV()
	e2, err := Open(context.Background(), Options{Dir: dir, Materializer: kv2, TableSize: 10000, BatchLinger: time.Millisecond})
	if err != nil {
		t.Fatalf("reopen after power loss: %v", err)
	}
	t.Cleanup(func() { _ = e2.Close() })
	info := e2.RebuildInfo()
	if !info.TornTailDetected || info.TornTailBytes <= 0 {
		t.Fatalf("expected torn tail detection, info=%+v", info)
	}
	if info.RestoredEntries != n {
		t.Fatalf("restored=%d want %d (torn records must not enter index)", info.RestoredEntries, n)
	}

	// All acknowledged requests must dedup against rebuilt memory.
	for i := 0; i < n; i++ {
		id := fmt.Sprintf("pl-%04d", i)
		r, err := e2.Commit(context.Background(), id, Write{Key: "key-" + id, Value: []byte("power")}.Encode())
		if err != nil {
			t.Fatalf("retry %s: %v", id, err)
		}
		if r.Seq != old[id].Seq || r.Offset != old[id].Offset {
			t.Fatalf("%s receipt changed after recovery: %+v vs %+v", id, r, old[id])
		}
	}

	// The torn request was never acknowledged and its frame was truncated, so
	// it is a fresh commit that succeeds exactly once.
	tornID := "pl-torn-request"
	rTorn, err := e2.Commit(context.Background(), tornID, Write{Key: "key-torn", Value: []byte("healed")}.Encode())
	if err != nil {
		t.Fatalf("commit torn id: %v", err)
	}
	if rTorn.Seq != 101 {
		t.Fatalf("torn id seq=%d want 101 (sequence counter must resume at valid prefix)", rTorn.Seq)
	}
	for attempt := 0; attempt < 8; attempt++ {
		r2, err := e2.Commit(context.Background(), tornID, Write{Key: "key-torn", Value: []byte("healed")}.Encode())
		if err != nil {
			t.Fatal(err)
		}
		if r2.Seq != rTorn.Seq {
			t.Fatalf("torn retry seq diverged: %d vs %d", r2.Seq, rTorn.Seq)
		}
	}

	counts := walIDCounts(t, e2)
	if len(counts) != n+1 {
		t.Fatalf("final distinct IDs=%d want %d (badcrc must be gone)", len(counts), n+1)
	}
	for id, c := range counts {
		if c != 1 {
			t.Fatalf("id %s has %d records after power-loss recovery", id, c)
		}
	}
	if _, ok := counts["pl-badcrc"]; ok {
		t.Fatal("CRC-corrupt frame must have been truncated")
	}
	if kv2.Len() != n+1 {
		t.Fatalf("KV keys=%d want %d", kv2.Len(), n+1)
	}
}

// TestPowerLoss_ProcessCrashReplay re-executes the test binary in a child
// process that commits concurrent retries and exits hard (os.Exit, no Close,
// no snapshot), mimicking SIGKILL/power loss of the serving process. The parent
// then opens the directory and verifies full-log fast rebuild + retry dedup.
func TestPowerLoss_ProcessCrashReplay(t *testing.T) {
	if os.Getenv("PL_CRASH_CHILD") == "1" {
		runCrashChild()
		return
	}
	if runtime.GOOS == "windows" {
		t.Skip("process re-exec helper is POSIX-oriented")
	}
	dir := t.TempDir()

	exe, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	cmd := exec.Command(exe, "-test.run=^TestPowerLoss_ProcessCrashReplay$", "-test.count=1")
	cmd.Env = append(os.Environ(),
		"PL_CRASH_CHILD=1",
		"PL_DIR="+dir,
	)
	output, err := cmd.CombinedOutput()
	if err == nil {
		t.Fatalf("crash child must exit nonzero, output:\n%s", output)
	}
	exitErr, ok := err.(*exec.ExitError)
	if !ok {
		t.Fatalf("child error type %T: %v", err, err)
	}
	t.Logf("crash child exited with code %d", exitErr.ExitCode())

	// No snapshot was written by the hard-killed child: rebuild is a full
	// WAL scan of the fsync'd prefix.
	if _, statErr := os.Stat(filepath.Join(dir, "dedup.snapshot")); !os.IsNotExist(statErr) {
		t.Fatalf("child must not leave a snapshot (stat err=%v)", statErr)
	}

	kv := NewKV()
	e, err := Open(context.Background(), Options{Dir: dir, Materializer: kv, TableSize: 10000, BatchLinger: time.Millisecond})
	if err != nil {
		t.Fatalf("parent reopen: %v", err)
	}
	t.Cleanup(func() { _ = e.Close() })
	info := e.RebuildInfo()
	if info.SnapshotLoaded || info.RestoredEntries != 50 || info.TailRecords != 50 {
		t.Fatalf("full replay info=%+v", info)
	}

	recs, err := wal.ScanFile(filepath.Join(dir, "wal.log"))
	if err != nil {
		t.Fatalf("scan child WAL: %v", err)
	}
	counts := make(map[string]int, 50)
	seqByID := make(map[string]uint64, 50)
	for _, rec := range recs {
		counts[rec.ID]++
		seqByID[rec.ID] = rec.Seq
	}
	if len(counts) != 50 {
		t.Fatalf("child WAL unique IDs=%d want 50", len(counts))
	}
	for id, c := range counts {
		if c != 1 {
			t.Fatalf("child WAL id %s count=%d", id, c)
		}
	}

	// The parent service retries every request with high fanout; all must be
	// served from rebuilt memory with the child's original sequence.
	var wg sync.WaitGroup
	errCh := make(chan error, 50*8)
	for i := 0; i < 50; i++ {
		id := fmt.Sprintf("crash-%04d", i)
		payload := Write{Key: "key-" + id, Value: []byte("crash")}.Encode()
		for j := 0; j < 8; j++ {
			wg.Add(1)
			go func(id string, payload []byte) {
				defer wg.Done()
				r, err := e.Commit(context.Background(), id, payload)
				if err != nil {
					errCh <- err
					return
				}
				if r.Seq != seqByID[id] {
					errCh <- fmt.Errorf("crash retry %s seq=%d want child seq=%d", id, r.Seq, seqByID[id])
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

	after, err := wal.ScanFile(filepath.Join(dir, "wal.log"))
	if err != nil {
		t.Fatal(err)
	}
	if len(after) != 50 {
		t.Fatalf("retries appended records: WAL frames=%d want 50", len(after))
	}
	if kv.Len() != 50 {
		t.Fatalf("rebuilt KV keys=%d want 50", kv.Len())
	}
	for i := 0; i < 50; i++ {
		id := fmt.Sprintf("crash-%04d", i)
		if got := kv.ApplyCount(id); got != 1 {
			t.Fatalf("crash-replayed KV Apply(%s)=%d want 1", id, got)
		}
	}
}

// runCrashChild is the child-process phase: commit overlapping retries and
// then terminate immediately without graceful Close.
func runCrashChild() {
	dir := os.Getenv("PL_DIR")
	if dir == "" {
		fmt.Fprintln(os.Stderr, "PL_DIR unset")
		os.Exit(2)
	}
	e, err := Open(context.Background(), Options{Dir: dir, TableSize: 10000, BatchLinger: time.Millisecond})
	if err != nil {
		fmt.Fprintln(os.Stderr, "child open:", err)
		os.Exit(2)
	}
	const ids = 50
	var wg sync.WaitGroup
	for i := 0; i < ids; i++ {
		id := fmt.Sprintf("crash-%04d", i)
		payload := Write{Key: "key-" + id, Value: []byte("crash")}.Encode()
		for j := 0; j < 8; j++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				if _, err := e.Commit(context.Background(), id, payload); err != nil {
					fmt.Fprintln(os.Stderr, "child commit:", err)
					os.Exit(3)
				}
			}()
		}
	}
	wg.Wait()
	// Give the barrier a moment? No: every Commit returns only after the
	// batch ticket is resolved (fsync done). Hard-exit now.
	os.Exit(137)
}
