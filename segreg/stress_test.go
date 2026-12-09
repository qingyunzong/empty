package segreg

import (
	"runtime"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func TestHighConcurrencyScanAndMerge(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{ReaperInterval: 2 * time.Millisecond})
	if err != nil {
		t.Fatal(err)
	}

	var initial []*Segment
	for i := 0; i < 3; i++ {
		seg, err := r.CreateSegment()
		if err != nil {
			t.Fatal(err)
		}
		fillSegment(t, seg, 128)
		initial = append(initial, seg)
	}

	runtime.GC()
	baselineFDs := openFDs(t)

	const readers = 24
	const merges = 200
	var readViews int64
	var readErrors int64
	var mergeErrors int64

	stop := make(chan struct{})
	mergesDone := make(chan struct{})
	var wg sync.WaitGroup

	// Readers: tight acquire -> verify every pinned segment -> release loops.
	for i := 0; i < readers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for {
				select {
				case <-stop:
					return
				default:
				}
				view, err := r.AcquireView()
				if err != nil {
					atomic.AddInt64(&readErrors, 1)
					return
				}
				if err := verifyView(t, view); err != nil {
					atomic.AddInt64(&readErrors, 1)
					view.Release()
					return
				}
				view.Release()
				atomic.AddInt64(&readViews, 1)
			}
		}()
	}

	// Merger: publish a new segment each round, then retire all other active
	// segments, emulating a level merge under continuous read traffic.
	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 0; i < merges; i++ {
			next, err := r.CreateSegment()
			if err != nil {
				atomic.AddInt64(&mergeErrors, 1)
				return
			}
			fillSegment(t, next, 128)

			r.mu.Lock()
			old := make([]ID, 0, len(r.activeIDs))
			for _, id := range r.activeIDs {
				if id != next.ID() {
					old = append(old, id)
				}
			}
			r.mu.Unlock()

			if err := r.InstallMerge(old...); err != nil {
				atomic.AddInt64(&mergeErrors, 1)
				return
			}
			if _, err := r.Reap(); err != nil {
				atomic.AddInt64(&mergeErrors, 1)
				return
			}
		}
		close(mergesDone)
	}()

	// Stats observer to also race the read-only paths.
	wg.Add(1)
	go func() {
		defer wg.Done()
		for {
			select {
			case <-stop:
				return
			default:
				_ = r.Stats()
				time.Sleep(time.Millisecond)
			}
		}
	}()

	select {
	case <-mergesDone:
	case <-time.After(20 * time.Second):
		t.Fatal("merge campaign did not finish in time")
	}
	close(stop)
	wg.Wait()

	if readErrors != 0 {
		t.Fatalf("read errors during concurrent scan: %d", readErrors)
	}
	if mergeErrors != 0 {
		t.Fatalf("merge errors: %d", mergeErrors)
	}
	if readViews < int64(readers) {
		t.Fatalf("too few reads completed: %d", readViews)
	}

	drainQueue(t, r, 10*time.Second)
	runtime.GC()

	stats := r.Stats()
	if stats.ActiveViews != 0 {
		t.Fatalf("leaked views: %d", stats.ActiveViews)
	}
	if stats.RetiredSegments != 0 {
		t.Fatalf("retire queue not empty: %d", stats.RetiredSegments)
	}
	if stats.ReapedSegments < int64(merges) {
		t.Fatalf("reaped %d, want at least %d", stats.ReapedSegments, merges)
	}

	afterFDs := openFDs(t)
	if afterFDs > baselineFDs+1 {
		t.Fatalf("fd leak under concurrency: baseline %d -> %d", baselineFDs, afterFDs)
	}

	// Post-restart reconciliation on the heavily churned directory must also
	// come up clean with no orphan files.
	if err := r.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	report, err := SweepDir(dir)
	if err != nil {
		t.Fatalf("final sweep: %v", err)
	}
	if len(report.OrphansRemoved) != 0 || len(report.Missing) != 0 {
		t.Fatalf("unexpected post-stress orphans/missing: %+v", report)
	}
	r2, err := Open(dir, Options{})
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	if st := r2.Stats(); st.RetiredSegments != 0 || st.ActiveSegments != 1 {
		t.Fatalf("post-stress reopen stats wrong: %+v", st)
	}
	if err := r2.Close(); err != nil {
		t.Fatal(err)
	}

	t.Logf("stress ok: %d views, %d merges, %d reaped, fds %d -> %d",
		readViews, merges, stats.ReapedSegments, baselineFDs, afterFDs)
}
