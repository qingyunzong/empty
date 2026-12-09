package segreg

import (
	"runtime"
	"testing"
	"time"
)

func TestFDLeakAcrossManyCycles(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{ReaperInterval: 5 * time.Millisecond})
	if err != nil {
		t.Fatal(err)
	}
	runtime.GC()
	baseline := openFDs(t)

	for cycle := 0; cycle < 60; cycle++ {
		seg, err := r.CreateSegment()
		if err != nil {
			t.Fatal(err)
		}
		fillSegment(t, seg, 16)
		view, err := r.AcquireView()
		if err != nil {
			t.Fatal(err)
		}
		if err := verifyView(t, view); err != nil {
			t.Fatal(err)
		}
		if err := r.Retire(seg.ID()); err != nil {
			t.Fatal(err)
		}
		view.Release()
	}

	drainQueue(t, r, 3*time.Second)
	runtime.GC()
	after := openFDs(t)
	if after > baseline+1 {
		t.Fatalf("fd leak: baseline %d -> %d", baseline, after)
	}

	stats := r.Stats()
	if stats.ReapedSegments != 60 || stats.RetiredSegments != 0 {
		t.Fatalf("unexpected stats after cycles: %+v", stats)
	}
	if err := r.Close(); err != nil {
		t.Fatal(err)
	}
	runtime.GC()
	closedFDs := openFDs(t)
	if closedFDs > baseline {
		t.Fatalf("fd leak after close: baseline %d -> %d", baseline, closedFDs)
	}
}

func TestLongLivedViewSpansManyMerges(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{ReaperInterval: 5 * time.Millisecond})
	if err != nil {
		t.Fatal(err)
	}

	var first *Segment
	for i := 0; i < 4; i++ {
		seg, err := r.CreateSegment()
		if err != nil {
			t.Fatal(err)
		}
		fillSegment(t, seg, 32)
		if first == nil {
			first = seg
		}
	}

	longView, err := r.AcquireView()
	if err != nil {
		t.Fatal(err)
	}

	// Five generations of merges create a replacement and retire every
	// currently active segment while the original view stays alive.
	for i := 0; i < 5; i++ {
		next, err := r.CreateSegment()
		if err != nil {
			t.Fatal(err)
		}
		fillSegment(t, next, 32)
		stats := r.Stats()
		active := make([]ID, 0, stats.ActiveSegments)
		r.mu.Lock()
		for _, id := range r.activeIDs {
			if id != next.ID() {
				active = append(active, id)
			}
		}
		r.mu.Unlock()
		if err := r.InstallMerge(active...); err != nil {
			t.Fatal(err)
		}
		if err := verifyView(t, longView); err != nil {
			t.Fatal(err)
		}
		if _, err := r.Reap(); err != nil {
			t.Fatal(err)
		}
	}

	if r.RetireQueueLen() == 0 {
		t.Fatal("expected retired segments to stay queued behind the long view")
	}
	if err := verifyView(t, longView); err != nil {
		t.Fatal(err)
	}
	longView.Release()
	drainQueue(t, r, 3*time.Second)

	if err := r.Close(); err != nil {
		t.Fatal(err)
	}
}
