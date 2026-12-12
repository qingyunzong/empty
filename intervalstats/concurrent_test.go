package intervalstats

import (
	"errors"
	"fmt"
	"sync"
	"testing"
)

// TestConcurrentReadWritePrune hammers the store from many goroutines with
// adds, historical range sums, gets and prunes. Run with -race to prove the
// absence of data races; the final state is checked against a model.
func TestConcurrentReadWritePrune(t *testing.T) {
	s, err := Open(t.TempDir(), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()

	const writers = 8
	const keysPerWriter = 25
	const opsPerWriter = 4000 // multiple of keysPerWriter*4

	var wg sync.WaitGroup
	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			for i := 0; i < opsPerWriter; i++ {
				key := fmt.Sprintf("w%02d-k%03d", w, i%keysPerWriter)
				if _, err := s.Add(key, 1); err != nil {
					t.Errorf("Add: %v", err)
					return
				}
			}
		}(w)
	}
	// Readers query historical snapshots concurrently with writes.
	stop := make(chan struct{})
	for r := 0; r < 4; r++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for {
				select {
				case <-stop:
					return
				default:
				}
				v := s.Version()
				if v == 0 {
					continue
				}
				if _, err := s.RangeSum(v, "w00", "w04"); err != nil &&
					!errors.Is(err, ErrVersionPruned) {
					t.Errorf("RangeSum: %v", err)
					return
				}
				if _, err := s.Get("w00-k000", v); err != nil &&
					!errors.Is(err, ErrVersionPruned) {
					t.Errorf("Get: %v", err)
					return
				}
			}
		}()
	}
	// A pruner advancing the horizon while readers may hold older versions.
	wg.Add(1)
	go func() {
		defer wg.Done()
		for {
			select {
			case <-stop:
				return
			default:
			}
			v := s.Version()
			if v > 100 {
				if err := s.Prune(v - 100); err != nil &&
					!errors.Is(err, ErrInvalidPrune) {
					t.Errorf("Prune: %v", err)
					return
				}
			}
		}
	}()

	// Wait for writers, then stop readers and pruner.
	done := make(chan struct{})
	go func() {
		// Wait only for the writer goroutines: they are the first `writers`
		// in the WaitGroup, so poll Version instead.
		for {
			if s.Version() >= writers*opsPerWriter {
				close(done)
				return
			}
		}
	}()
	<-done
	close(stop)
	wg.Wait()

	if got, want := s.Version(), uint64(writers*opsPerWriter); got != want {
		t.Fatalf("Version() = %d, want %d", got, want)
	}
	// Each writer added 1 to each of its keys opsPerWriter/keysPerWriter times.
	perKey := int64(opsPerWriter / keysPerWriter)
	total, err := s.RangeSum(s.Version(), "", "")
	if err != nil {
		t.Fatal(err)
	}
	if want := perKey * keysPerWriter * writers; total != want {
		t.Fatalf("total = %d, want %d", total, want)
	}
	for w := 0; w < writers; w++ {
		got, err := s.Get(fmt.Sprintf("w%02d-k%03d", w, 7), s.Version())
		if err != nil {
			t.Fatal(err)
		}
		if got != perKey {
			t.Fatalf("writer %d key 7 = %d, want %d", w, got, perKey)
		}
	}
}
