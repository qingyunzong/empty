package segreg

import (
	"os"
	"testing"
	"time"
)

func TestBackgroundReaperReclaimsWithoutExplicitReap(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{ReaperInterval: 5 * time.Millisecond})
	if err != nil {
		t.Fatal(err)
	}
	seg, err := r.CreateSegment()
	if err != nil {
		t.Fatal(err)
	}
	fillSegment(t, seg, 24)
	view, err := r.AcquireView()
	if err != nil {
		t.Fatal(err)
	}
	if err := r.Retire(seg.ID()); err != nil {
		t.Fatal(err)
	}

	// While the view is live, the background reaper must not close the segment.
	time.Sleep(40 * time.Millisecond)
	if r.RetireQueueLen() != 1 {
		t.Fatalf("reaper reclaimed pinned segment early, len=%d", r.RetireQueueLen())
	}
	if err := verifyView(t, view); err != nil {
		t.Fatal(err)
	}

	view.Release()
	drainQueue(t, r, 2*time.Second)
	if _, err := os.Stat(seg.Path()); !os.IsNotExist(err) {
		t.Fatal("background reaper did not remove segment file")
	}
	if err := r.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestOpenEmptyDirAndManifestRoundTrip(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	if st := r.Stats(); st.ActiveSegments != 0 || st.OpenDescriptors != 1 {
		t.Fatalf("empty open stats wrong: %+v", st)
	}
	s, err := r.CreateSegment()
	if err != nil {
		t.Fatal(err)
	}
	if err := r.Close(); err != nil {
		t.Fatal(err)
	}

	r2, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	if st := r2.Stats(); st.ActiveSegments != 1 || st.RetiredSegments != 0 {
		t.Fatalf("manifest round trip wrong: %+v", st)
	}
	if seg := r2.segments[s.ID()]; seg == nil || seg.ID() != s.ID() {
		t.Fatal("segment not restored from manifest")
	}
	if err := r2.Close(); err != nil {
		t.Fatal(err)
	}
}
