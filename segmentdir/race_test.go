package segmentdir

import (
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
)

// TestConcurrentCommitAndSnapshot hammers the directory from many goroutines:
// writers repeatedly replace the single active segment while readers take and
// release snapshots. Run with -race to prove zero data races, and afterwards
// verify every active range is disjoint and every reclaimed file was truly
// unreferenced.
func TestConcurrentCommitAndSnapshot(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	d, err := Open(dir, Config{SyncInterval: 0})
	if err != nil {
		t.Fatal(err)
	}
	defer d.Close()

	const writers = 4
	const readers = 4
	const iterations = 200
	var wg sync.WaitGroup
	var commits int64
	var snapshots int64

	// One disjoint key slot per writer keeps concurrent commits valid: each
	// writer only ever replaces its own slot's current segment.
	for w := 0; w < writers; w++ {
		key := []byte{byte('a' + w)}
		file := fmt.Sprintf("init-%d", w)
		if err := d.WriteSegmentFile(file, []byte("v")); err != nil {
			t.Fatal(err)
		}
		if _, err := d.Register(NewSegment{File: file, MinKey: key, MaxKey: key}); err != nil {
			t.Fatal(err)
		}
	}

	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			key := []byte{byte('a' + w)}
			for i := 0; i < iterations; i++ {
				old, ok := d.Lookup(key)
				if !ok {
					t.Errorf("slot %d segment missing", w)
					return
				}
				file := fmt.Sprintf("seg-%d-%d", w, i)
				if err := d.WriteSegmentFile(file, []byte("payload")); err != nil {
					t.Errorf("write segment: %v", err)
					return
				}
				_, err := d.Commit(
					[]NewSegment{{File: file, MinKey: key, MaxKey: key}},
					[]uint64{old.ID},
				)
				if err != nil {
					t.Errorf("commit: %v", err)
					return
				}
				atomic.AddInt64(&commits, 1)
			}
		}(w)
	}

	for r := 0; r < readers; r++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < iterations*writers; i++ {
				snap, err := d.Snapshot()
				if err != nil {
					t.Errorf("snapshot: %v", err)
					return
				}
				segs := snap.Segments()
				if len(segs) != writers {
					t.Errorf("snapshot has %d segments, want %d", len(segs), writers)
					snap.Release()
					return
				}
				for _, seg := range segs {
					// Every pinned segment file must exist for the snapshot's lifetime.
					if _, err := os.ReadFile(filepath.Join(dir, seg.File)); err != nil {
						t.Errorf("pinned file %s unreadable: %v", seg.File, err)
					}
				}
				snap.Release()
				atomic.AddInt64(&snapshots, 1)
			}
		}()
	}

	wg.Wait()
	if atomic.LoadInt64(&commits) != writers*iterations {
		t.Fatal("not all commits landed")
	}
	t.Logf("commits=%d snapshots=%d", commits, snapshots)

	active, _ := d.ActiveSegments()
	if len(active) != writers {
		t.Fatalf("final active set size %d, want %d", len(active), writers)
	}
	// Reopen and prove the durable active set is exactly one disjoint segment.
	d.Close()
	d2, err := Open(dir, Config{})
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer d2.Close()
	got, _ := d2.ActiveSegments()
	if len(got) != writers {
		t.Fatalf("recovered active set %v", got)
	}
	for i := 1; i < len(got); i++ {
		if overlaps(got[i-1].rangeOf(), got[i].rangeOf()) {
			t.Fatalf("recovered ranges overlap: %+v", got)
		}
	}
}

// TestConcurrentSnapshotRefCounts keeps long-lived snapshots while commits
// obsolete their segments, then releases them concurrently and checks that no
// referenced segment was reclaimed prematurely.
func TestConcurrentSnapshotRefCounts(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "seg")
	d, err := Open(dir, Config{})
	if err != nil {
		t.Fatal(err)
	}
	defer d.Close()

	var snaps []*Snapshot
	for round := 0; round < 20; round++ {
		active, _ := d.ActiveSegments()
		file := fmt.Sprintf("r-%d", round)
		_ = d.WriteSegmentFile(file, []byte("x"))
		if round == 0 {
			d.Register(NewSegment{File: file, MinKey: []byte("k"), MaxKey: []byte("k")})
		} else {
			d.Commit(
				[]NewSegment{{File: file, MinKey: []byte("k"), MaxKey: []byte("k")}},
				[]uint64{active[0].ID},
			)
		}
		snap, _ := d.Snapshot()
		snaps = append(snaps, snap)
	}

	// Every segment pinned by a retained snapshot must still be on disk.
	for _, snap := range snaps {
		file := snap.Segments()[0].File
		if _, err := os.ReadFile(filepath.Join(dir, file)); err != nil {
			t.Fatalf("pinned segment %s reclaimed early: %v", file, err)
		}
	}

	var wg sync.WaitGroup
	for _, snap := range snaps {
		wg.Add(1)
		go func(s *Snapshot) {
			defer wg.Done()
			s.Release()
		}(snap)
	}
	wg.Wait()
	d.waitForReclaim()

	// After all releases, no obsolete entries may remain referenced.
	for _, e := range d.entries {
		if e.refs.Load() != 0 {
			t.Fatalf("segment %d still referenced after all releases", e.seg.ID)
		}
	}
}
