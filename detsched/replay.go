package detsched

import (
	"bytes"
	"fmt"
)

// Replay loads the durable log at path into records and re-executes them from
// an empty store using workers goroutines. It returns the reconstructed store,
// its deterministic snapshot bytes and the scheduler statistics.
//
// Replay runs the exact same dependency-graph scheduler as the live path, so
// the result depends only on the log contents: node identity, timing and
// worker count cannot change the final state.
func Replay(path string, workers int) (*Store, []byte, Stats, error) {
	recs, err := ReadAll(path)
	if err != nil {
		return nil, nil, Stats{}, err
	}
	store := NewStore()
	st := NewScheduler(store, workers).Execute(recs)
	return store, store.Snapshot(), st, nil
}

// ReplayRecords re-executes an already-loaded record slice (for example the
// intact prefix returned alongside ErrTruncated) and returns the store and
// its deterministic snapshot.
func ReplayRecords(recs []Record, workers int) (*Store, []byte) {
	store := NewStore()
	NewScheduler(store, workers).Execute(recs)
	return store, store.Snapshot()
}

// VerifyReplay re-executes the log at path runs times across the given worker
// counts and asserts every run produces a byte-identical snapshot. The first
// run's snapshot is also compared against want when want is non-nil, which
// lets a caller validate replay against the live node's committed state.
//
// Passing several worker counts (e.g. 1, 2, 8) proves determinism under both
// serial and concurrent scheduling.
func VerifyReplay(path string, runs int, workerCounts []int, want []byte) ([]byte, error) {
	if runs < 1 {
		runs = 1
	}
	if len(workerCounts) == 0 {
		workerCounts = []int{1}
	}

	var reference []byte
	for r := 0; r < runs; r++ {
		for _, workers := range workerCounts {
			_, snap, _, err := Replay(path, workers)
			if err != nil {
				return nil, err
			}
			if reference == nil {
				reference = snap
				if want != nil && !bytes.Equal(reference, want) {
					return reference, fmt.Errorf("detsched: replay snapshot diverges from live state")
				}
				continue
			}
			if !bytes.Equal(reference, snap) {
				return reference, fmt.Errorf("detsched: non-deterministic replay at run %d workers %d", r+1, workers)
			}
		}
	}
	return reference, nil
}
