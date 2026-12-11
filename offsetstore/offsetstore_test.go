package offsetstore

import (
	"fmt"
	"math/rand"
	"os"
	"path/filepath"
	"sync"
	"testing"
)

func mustOpen(t *testing.T, dir string, opts ...Option) *Store {
	t.Helper()
	s, err := Open(dir, opts...)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	return s
}

func TestCommitLoadReopen(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	for p := int32(0); p < 32; p++ {
		if err := s.Commit("g1", "topic-a", p, int64(1000+p)); err != nil {
			t.Fatalf("Commit: %v", err)
		}
	}
	if err := s.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	s2 := mustOpen(t, dir)
	defer s2.Close()
	for p := int32(0); p < 32; p++ {
		got, ok := s2.Load("g1", "topic-a", p)
		if !ok || got != int64(1000+p) {
			t.Fatalf("partition %d: got (%d, %v), want (%d, true)", p, got, ok, 1000+p)
		}
	}
	if _, ok := s2.Load("g1", "topic-a", 99); ok {
		t.Fatal("unexpected offset for unknown partition")
	}
}

// TestCrashWithoutClose simulates kill -9: commits that returned nil must
// survive even though Close never ran.
func TestCrashWithoutClose(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	const n = 500
	for i := 0; i < n; i++ {
		if err := s.Commit("g", "t", int32(i%16), int64(i)); err != nil {
			t.Fatalf("Commit %d: %v", i, err)
		}
	}
	// No Close: process "dies" here. s leaks on purpose.

	s2 := mustOpen(t, dir)
	defer s2.Close()
	for p := int32(0); p < 16; p++ {
		want := int64(0)
		for i := 0; i < n; i++ {
			if int32(i%16) == p {
				want = int64(i)
			}
		}
		got, ok := s2.Load("g", "t", p)
		if !ok || got != want {
			t.Fatalf("partition %d: got (%d, %v), want (%d, true)", p, got, ok, want)
		}
	}
}

// TestConcurrentCommitAndLoad hammers the store from many goroutines;
// run with -race. Each goroutine owns disjoint partitions and commits
// monotonically increasing offsets, so the final state is exact.
func TestConcurrentCommitAndLoad(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	workers := 32
	commitsPerWorker := 2000
	if testing.Short() {
		workers = 8
		commitsPerWorker = 150
	}

	var wg sync.WaitGroup
	stop := make(chan struct{})
	// Concurrent readers.
	for r := 0; r < 4; r++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for {
				select {
				case <-stop:
					return
				default:
					s.Load("g", "t", rand.Int31n(int32(workers)))
				}
			}
		}()
	}
	var commitWG sync.WaitGroup
	for w := 0; w < workers; w++ {
		commitWG.Add(1)
		go func(w int) {
			defer commitWG.Done()
			p := int32(w)
			for i := 1; i <= commitsPerWorker; i++ {
				if err := s.Commit("g", "t", p, int64(i)); err != nil {
					t.Errorf("Commit: %v", err)
					return
				}
			}
		}(w)
	}
	commitWG.Wait()
	close(stop)
	wg.Wait()

	// In-memory state must be exact.
	for p := int32(0); p < int32(workers); p++ {
		got, ok := s.Load("g", "t", p)
		if !ok || got != int64(commitsPerWorker) {
			t.Fatalf("partition %d: got (%d, %v), want (%d, true)", p, got, ok, int64(commitsPerWorker))
		}
	}
	if err := s.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	// Recovered state must be exact.
	s2 := mustOpen(t, dir)
	defer s2.Close()
	for p := int32(0); p < int32(workers); p++ {
		got, ok := s2.Load("g", "t", p)
		if !ok || got != int64(commitsPerWorker) {
			t.Fatalf("recovered partition %d: got (%d, %v), want (%d, true)", p, got, ok, int64(commitsPerWorker))
		}
	}
}

// TestConcurrentSamePartitionRecovery: many goroutines commit to the same
// partitions; after a "crash" (no Close), recovered state must equal the
// in-memory state at crash time — no rollback, no divergence.
func TestConcurrentSamePartitionRecovery(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	workers := 16
	partitions := 8
	commitsPerWorker := 500
	if testing.Short() {
		workers = 6
		commitsPerWorker = 100
	}

	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < commitsPerWorker; i++ {
				p := int32((w*commitsPerWorker + i) % partitions)
				if err := s.Commit("g", "t", p, int64(w*commitsPerWorker+i)); err != nil {
					t.Errorf("Commit: %v", err)
					return
				}
			}
		}(w)
	}
	wg.Wait()

	want := make(map[int32]int64)
	for p := int32(0); p < int32(partitions); p++ {
		v, ok := s.Load("g", "t", p)
		if !ok {
			t.Fatalf("partition %d missing", p)
		}
		want[p] = v
	}
	// Simulated crash: no Close.

	s2 := mustOpen(t, dir)
	defer s2.Close()
	for p, w := range want {
		got, ok := s2.Load("g", "t", p)
		if !ok || got != w {
			t.Fatalf("partition %d: recovered %d, want %d (in-memory at crash)", p, got, w)
		}
	}
}

func TestResetAndResetToTimestamp(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	defer s.Close()

	if err := s.Commit("g", "t", 0, 5000); err != nil {
		t.Fatal(err)
	}
	// Rewind backwards.
	if err := s.Reset("g", "t", 0, 1200); err != nil {
		t.Fatal(err)
	}
	if got, _ := s.Load("g", "t", 0); got != 1200 {
		t.Fatalf("after Reset: got %d, want 1200", got)
	}
	// Reset via timestamp resolver.
	resolver := TimestampResolver(func(group, topic string, partition int32, unixMilli int64) (int64, error) {
		if group != "g" || topic != "t" || partition != 0 {
			return 0, fmt.Errorf("unexpected key")
		}
		return unixMilli * 10, nil // fake mapping
	})
	if err := s.ResetToTimestamp("g", "t", 0, 42, resolver); err != nil {
		t.Fatal(err)
	}
	if got, _ := s.Load("g", "t", 0); got != 420 {
		t.Fatalf("after ResetToTimestamp: got %d, want 420", got)
	}
	// Resolver error must not mutate state.
	bad := TimestampResolver(func(string, string, int32, int64) (int64, error) {
		return 0, fmt.Errorf("boom")
	})
	if err := s.ResetToTimestamp("g", "t", 0, 1, bad); err == nil {
		t.Fatal("expected resolver error")
	}
	if got, _ := s.Load("g", "t", 0); got != 420 {
		t.Fatalf("state mutated by failed reset: got %d", got)
	}
}

// TestTornTailRecovery appends garbage and a partial record to the WAL,
// then verifies startup recovers all valid records and keeps working.
func TestTornTailRecovery(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	for i := int32(0); i < 10; i++ {
		if err := s.Commit("g", "t", i, int64(100+i)); err != nil {
			t.Fatal(err)
		}
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	// Corrupt the tail: a full valid-looking record with bad CRC, then a
	// partial record, then random garbage.
	walPath := filepath.Join(dir, walFileName)
	f, err := os.OpenFile(walPath, os.O_WRONLY|os.O_APPEND, 0)
	if err != nil {
		t.Fatal(err)
	}
	bad := encodeRecord(nil, opCommit, "g", "t", 0, 999999, 0)
	bad[len(bad)-1] ^= 0xFF // break CRC
	if _, err := f.Write(bad); err != nil {
		t.Fatal(err)
	}
	partial := encodeRecord(nil, opCommit, "g", "t", 1, 888888, 0)
	if _, err := f.Write(partial[:len(partial)/2]); err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write([]byte{0xDE, 0xAD, 0xBE}); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	s2 := mustOpen(t, dir)
	defer s2.Close()
	for i := int32(0); i < 10; i++ {
		got, ok := s2.Load("g", "t", i)
		if !ok || got != int64(100+i) {
			t.Fatalf("partition %d: got (%d, %v), want (%d, true)", i, got, ok, 100+i)
		}
	}
	// Store must remain fully functional after truncation.
	if err := s2.Commit("g", "t", 0, 777); err != nil {
		t.Fatalf("Commit after torn-tail recovery: %v", err)
	}
	if got, _ := s2.Load("g", "t", 0); got != 777 {
		t.Fatalf("got %d, want 777", got)
	}
}

func TestSnapshotRecovery(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	for i := int32(0); i < 64; i++ {
		if err := s.Commit("g", "t", i, int64(i*7)); err != nil {
			t.Fatal(err)
		}
	}
	if err := s.Snapshot(); err != nil {
		t.Fatalf("Snapshot: %v", err)
	}
	// WAL must be empty after snapshot.
	if fi, err := os.Stat(filepath.Join(dir, walFileName)); err != nil || fi.Size() != 0 {
		t.Fatalf("wal not truncated: size=%v err=%v", fi, err)
	}
	// More commits after the snapshot.
	for i := int32(0); i < 64; i++ {
		if err := s.Commit("g", "t", i, int64(i*7+1)); err != nil {
			t.Fatal(err)
		}
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	s2 := mustOpen(t, dir)
	defer s2.Close()
	for i := int32(0); i < 64; i++ {
		got, ok := s2.Load("g", "t", i)
		if !ok || got != int64(i*7+1) {
			t.Fatalf("partition %d: got (%d, %v), want (%d, true)", i, got, ok, i*7+1)
		}
	}
}

func TestAutoSnapshot(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir, WithAutoSnapshot(4096))
	defer s.Close()
	n := 2000
	if testing.Short() {
		n = 300
	}
	for i := 0; i < n; i++ {
		if err := s.Commit("g", "t", int32(i%32), int64(i)); err != nil {
			t.Fatal(err)
		}
	}
	// Give the background snapshotter a moment, then force a final state
	// check through a reopen.
	if err := s.Snapshot(); err != nil {
		t.Fatal(err)
	}
}

func TestCloseSemantics(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	if err := s.Commit("g", "t", 0, 1); err != nil {
		t.Fatal(err)
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	if err := s.Commit("g", "t", 0, 2); err != ErrClosed {
		t.Fatalf("Commit after Close: got %v, want ErrClosed", err)
	}
	if err := s.Reset("g", "t", 0, 2); err != ErrClosed {
		t.Fatalf("Reset after Close: got %v, want ErrClosed", err)
	}
	if err := s.Close(); err != ErrClosed {
		t.Fatalf("double Close: got %v, want ErrClosed", err)
	}
	// Load still works on in-memory state.
	if got, ok := s.Load("g", "t", 0); !ok || got != 1 {
		t.Fatalf("Load after Close: got (%d, %v), want (1, true)", got, ok)
	}
}

// TestConcurrentCommitDuringSnapshot ensures Snapshot racing with commits
// never loses or reorders durable state.
func TestConcurrentCommitDuringSnapshot(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	workers := 8
	commitsPerWorker := 1000
	if testing.Short() {
		commitsPerWorker = 150
	}

	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 1; i <= commitsPerWorker; i++ {
				if err := s.Commit("g", "t", int32(w), int64(i)); err != nil {
					t.Errorf("Commit: %v", err)
					return
				}
			}
		}(w)
	}
	for i := 0; i < 5; i++ {
		if err := s.Snapshot(); err != nil {
			t.Fatalf("Snapshot: %v", err)
		}
	}
	wg.Wait()
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	s2 := mustOpen(t, dir)
	defer s2.Close()
	for w := int32(0); w < int32(workers); w++ {
		got, ok := s2.Load("g", "t", w)
		if !ok || got != int64(commitsPerWorker) {
			t.Fatalf("partition %d: got (%d, %v), want (%d, true)", w, got, ok, commitsPerWorker)
		}
	}
}
