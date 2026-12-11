package offsetstore

import (
	"sync"
	"testing"
	"time"
)

// TestCommitAsyncFlush: async commits become durable after Flush, and
// survive a subsequent "crash" (reopen without Close).
func TestCommitAsyncFlush(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	for i := int32(0); i < 64; i++ {
		if err := s.CommitAsync("g", "t", i, int64(i*3)); err != nil {
			t.Fatal(err)
		}
	}
	if err := s.Flush(); err != nil {
		t.Fatal(err)
	}
	// Simulated crash: no Close.

	s2 := mustOpen(t, dir)
	defer s2.Close()
	for i := int32(0); i < 64; i++ {
		got, ok := s2.Load("g", "t", i)
		if !ok || got != int64(i*3) {
			t.Fatalf("partition %d: got (%d, %v), want (%d, true)", i, got, ok, i*3)
		}
	}
}

// TestCommitAsyncBackgroundFlush: with a flush interval, async commits
// become durable without an explicit Flush.
func TestCommitAsyncBackgroundFlush(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir, WithFlushInterval(20*time.Millisecond))
	defer s.Close()
	if err := s.CommitAsync("g", "t", 0, 42); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		if !s.dirty.Load() {
			return // background flusher synced
		}
		time.Sleep(5 * time.Millisecond)
	}
	t.Fatal("background flusher did not sync within 5s")
}

// TestConcurrentAsyncCommitAndLoad is the race-detector target for the
// async path: many goroutines commit and load concurrently.
func TestConcurrentAsyncCommitAndLoad(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	workers := 32
	commitsPerWorker := 2000
	if testing.Short() {
		workers = 8
		commitsPerWorker = 300
	}
	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			p := int32(w)
			for i := 1; i <= commitsPerWorker; i++ {
				if err := s.CommitAsync("g", "t", p, int64(i)); err != nil {
					t.Errorf("CommitAsync: %v", err)
					return
				}
				if i%97 == 0 {
					s.Load("g", "t", p)
				}
			}
		}(w)
	}
	wg.Wait()
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	s2 := mustOpen(t, dir)
	defer s2.Close()
	for p := int32(0); p < int32(workers); p++ {
		got, ok := s2.Load("g", "t", p)
		if !ok || got != int64(commitsPerWorker) {
			t.Fatalf("partition %d: got (%d, %v), want (%d, true)", p, got, ok, commitsPerWorker)
		}
	}
}

// TestMixedSyncAsync: sync and async commits interleaved; final state must
// be exact after a clean close and reopen.
func TestMixedSyncAsync(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	var wg sync.WaitGroup
	for w := 0; w < 8; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			p := int32(w)
			for i := 1; i <= 200; i++ {
				var err error
				if i%2 == 0 {
					err = s.Commit("g", "t", p, int64(i))
				} else {
					err = s.CommitAsync("g", "t", p, int64(i))
				}
				if err != nil {
					t.Errorf("commit: %v", err)
					return
				}
			}
		}(w)
	}
	wg.Wait()
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	s2 := mustOpen(t, dir)
	defer s2.Close()
	for p := int32(0); p < 8; p++ {
		got, ok := s2.Load("g", "t", p)
		if !ok || got != 200 {
			t.Fatalf("partition %d: got (%d, %v), want (200, true)", p, got, ok)
		}
	}
}
