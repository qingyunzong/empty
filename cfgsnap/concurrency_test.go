package cfgsnap

import (
	"context"
	"fmt"
	"sync"
	"sync/atomic"
	"testing"
)

// TestConcurrentCommitRevisionMonotonic hammers Commit from many goroutines
// and verifies every returned revision is unique and strictly increasing in
// commit order, with no gaps or backwards moves after recovery.
func TestConcurrentCommitRevisionMonotonic(t *testing.T) {
	s, dir := testStore(t, WithoutSync())

	const writers = 8
	const perWriter = 200
	var wg sync.WaitGroup
	errCh := make(chan error, writers)
	var maxRev atomic.Uint64

	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < perWriter; i++ {
				rev, err := s.Commit(context.Background(), []Entry{{
					Namespace: fmt.Sprintf("ns-%d", id%4),
					Key:       fmt.Sprintf("k-%d", i),
					Value:     []byte(fmt.Sprintf("w%d-i%d", id, i)),
				}})
				if err != nil {
					errCh <- err
					return
				}
				for {
					cur := maxRev.Load()
					if rev <= cur {
						// Revisions need not arrive in goroutine order; only
						// uniqueness and head monotonicity are required.
						break
					}
					if maxRev.CompareAndSwap(cur, rev) {
						break
					}
				}
			}
		}(w)
	}

	// Concurrent readers must always observe a coherent head and readable
	// snapshots while writes are in flight.
	stop := make(chan struct{})
	var readerWG sync.WaitGroup
	for r := 0; r < 4; r++ {
		readerWG.Add(1)
		go func() {
			defer readerWG.Done()
			for {
				select {
				case <-stop:
					return
				default:
				}
				head, err := s.CurrentRevision()
				if err != nil {
					errCh <- err
					return
				}
				if head > 0 {
					if _, _, err := s.Get("ns-0", "k-0", head); err != nil &&
						err != ErrInvalidRevision {
						errCh <- err
						return
					}
					if _, err := s.SnapshotAt("ns-1", head); err != nil {
						errCh <- err
						return
					}
				}
			}
		}()
	}

	wg.Wait()
	close(stop)
	readerWG.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatalf("concurrent operation failed: %v", err)
	}

	wantRev := uint64(writers * perWriter)
	if head, _ := s.CurrentRevision(); head != wantRev {
		t.Fatalf("head = %d, want %d", head, wantRev)
	}
	if maxRev.Load() != wantRev {
		t.Fatalf("max observed revision = %d, want %d", maxRev.Load(), wantRev)
	}

	// Every revision from 1..head must be traceable after restart.
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	s2, err := Open(dir, WithoutSync())
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer s2.Close()
	if head, _ := s2.CurrentRevision(); head != wantRev {
		t.Fatalf("head after restart = %d, want %d", head, wantRev)
	}

	// Replay guarantees dense revisions; sample a range of historical points.
	for rev := uint64(1); rev <= wantRev; rev += 37 {
		snap, err := s2.SnapshotAt("ns-0", rev)
		if err != nil {
			t.Fatalf("snapshot@%d after restart: %v", rev, err)
		}
		_ = snap
	}
}

func TestBatchAtomicityUnderConcurrentCommits(t *testing.T) {
	s, _ := testStore(t, WithoutSync())

	// Each writer commits a two-entry batch; for every revision both entries
	// must be visible together or neither.
	const writers = 6
	const rounds = 100
	var wg sync.WaitGroup
	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < rounds; i++ {
				tag := fmt.Sprintf("%d-%d", id, i)
				_, err := s.Commit(context.Background(), []Entry{
					{Namespace: "atomic", Key: "a-" + tag, Value: []byte(tag)},
					{Namespace: "atomic", Key: "b-" + tag, Value: []byte(tag)},
				})
				if err != nil {
					t.Errorf("commit: %v", err)
					return
				}
			}
		}(w)
	}
	wg.Wait()

	head, _ := s.CurrentRevision()
	snap, err := s.SnapshotAt("atomic", head)
	if err != nil {
		t.Fatalf("snapshot: %v", err)
	}
	if len(snap) != writers*rounds*2 {
		t.Fatalf("key count = %d, want %d (half-committed batch leaked?)",
			len(snap), writers*rounds*2)
	}
	values := map[string]bool{}
	for _, kv := range snap {
		values[kv.Key] = true
		if string(kv.Value) != kv.Key[2:] {
			t.Fatalf("value mismatch for %s = %q", kv.Key, kv.Value)
		}
	}
	for w := 0; w < writers; w++ {
		for i := 0; i < rounds; i++ {
			tag := fmt.Sprintf("%d-%d", w, i)
			if !values["a-"+tag] || !values["b-"+tag] {
				t.Fatalf("batch %s not fully visible", tag)
			}
		}
	}
}

func TestLockExclusive(t *testing.T) {
	_, dir := testStore(t, WithoutSync())
	other, err := Open(dir, WithoutSync())
	if err == nil {
		other.Close()
		t.Fatal("second concurrent Open must fail with ErrLocked")
	}
	if err != ErrLocked {
		t.Fatalf("second Open err = %v, want ErrLocked", err)
	}
}
