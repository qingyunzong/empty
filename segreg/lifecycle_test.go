package segreg

import (
	"os"
	"testing"
)

func TestBasicLifecycleAndReap(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{})
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	s1, err := r.CreateSegment()
	if err != nil {
		t.Fatalf("create: %v", err)
	}
	fillSegment(t, s1, 64)
	s2, err := r.CreateSegment()
	if err != nil {
		t.Fatalf("create: %v", err)
	}
	fillSegment(t, s2, 128)

	view, err := r.AcquireView()
	if err != nil {
		t.Fatalf("view: %v", err)
	}
	if got := len(view.segments); got != 2 {
		t.Fatalf("view has %d segments, want 2", got)
	}
	if err := verifyView(t, view); err != nil {
		t.Fatal(err)
	}

	if err := r.InstallMerge(s1.ID()); err != nil {
		t.Fatalf("merge: %v", err)
	}
	if _, err := os.Stat(s1.Path()); err != nil {
		t.Fatalf("retired segment file must remain on disk: %v", err)
	}
	res, err := r.Reap()
	if err != nil {
		t.Fatalf("reap: %v", err)
	}
	if res.Reaped != 0 || res.Remaining != 1 {
		t.Fatalf("pinned segment reaped early: %+v", res)
	}
	if err := verifyView(t, view); err != nil {
		t.Fatal(err)
	}

	view.Release()
	res, err = r.Reap()
	if err != nil {
		t.Fatalf("reap after release: %v", err)
	}
	if res.Reaped != 1 || res.Remaining != 0 {
		t.Fatalf("segment not reaped after release: %+v", res)
	}
	if _, err := os.Stat(s1.Path()); !os.IsNotExist(err) {
		t.Fatalf("reaped segment file still present: %v", err)
	}
	if s1.RefCount() >= 0 {
		t.Fatalf("reaped segment refcount not finalized: %d", s1.RefCount())
	}

	stats := r.Stats()
	if stats.ActiveSegments != 1 || stats.ReapedSegments != 1 || stats.ActiveViews != 0 {
		t.Fatalf("unexpected stats: %+v", stats)
	}
	if err := r.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
}

func TestGenerationMonotonicAndViewIsolation(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{})
	if err != nil {
		t.Fatalf("open: %v", err)
	}

	v1, err := r.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	s, err := r.CreateSegment()
	if err != nil {
		t.Fatal(err)
	}
	fillSegment(t, s, 16)
	v2, err := r.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	if v2.Generation() <= v1.Generation() {
		t.Fatalf("generations not monotonic: %d -> %d", v1.Generation(), v2.Generation())
	}
	if len(v1.segments) != 0 || len(v2.segments) != 1 {
		t.Fatalf("view isolation broken: %d / %d", len(v1.segments), len(v2.segments))
	}

	if err := r.Retire(s.ID()); err != nil {
		t.Fatal(err)
	}
	v2.Release()
	res, err := r.Reap()
	if err != nil {
		t.Fatal(err)
	}
	if res.Reaped != 0 {
		t.Fatalf("generation water mark violated: %+v", res)
	}
	v1.Release()
	res, err = r.Reap()
	if err != nil {
		t.Fatal(err)
	}
	if res.Reaped != 1 {
		t.Fatalf("expected reaping after oldest view released: %+v", res)
	}

	if err := r.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
}

func TestRetireIdempotentAndReapedRead(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	s, err := r.CreateSegment()
	if err != nil {
		t.Fatal(err)
	}
	fillSegment(t, s, 8)
	view, err := r.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	view.Release()

	if err := r.Retire(s.ID(), s.ID(), 9999); err != nil {
		t.Fatalf("retire: %v", err)
	}
	if err := r.Retire(s.ID()); err != nil {
		t.Fatalf("double retire should be a no-op: %v", err)
	}
	if _, err := r.Reap(); err != nil {
		t.Fatal(err)
	}
	buf := make([]byte, 8)
	if _, err := s.ReadAt(buf, 0); err != ErrSegmentRetired {
		t.Fatalf("reaped read error = %v, want ErrSegmentRetired", err)
	}
	if err := r.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestCloseWhileViewActive(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := r.CreateSegment(); err != nil {
		t.Fatal(err)
	}
	view, err := r.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	if err := r.Close(); err != ErrViewActive {
		t.Fatalf("close error = %v, want ErrViewActive", err)
	}
	view.Release()
	if err := r.Close(); err != nil {
		t.Fatalf("close after release: %v", err)
	}
	if _, err := r.AcquireView(); err != ErrClosed {
		t.Fatalf("acquire after close error = %v, want ErrClosed", err)
	}
}
