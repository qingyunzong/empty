package segreg

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestRestartReconcileOrphansAndJournal(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	var live []ID
	for i := 0; i < 3; i++ {
		seg, err := r.CreateSegment()
		if err != nil {
			t.Fatal(err)
		}
		fillSegment(t, seg, 32)
		live = append(live, seg.ID())
	}
	if err := r.Retire(live[0]); err != nil {
		t.Fatal(err)
	}
	r.closeNoReap = true
	if err := r.Close(); err != nil {
		t.Fatal(err)
	}

	orphan := filepath.Join(dir, segPrefix+"999999"+segSuffix)
	if err := os.WriteFile(orphan, make([]byte, 40), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "stray.tmp"), []byte("x"), 0o644); err != nil {
		t.Fatal(err)
	}

	report, err := SweepDir(dir)
	if err != nil {
		t.Fatalf("sweep: %v", err)
	}
	if len(report.OrphansRemoved) != 1 || report.OrphansRemoved[0] != 999999 || report.OrphanBytes != 40 {
		t.Fatalf("standalone orphan sweep wrong: %+v", report)
	}
	if _, err := os.Stat(orphan); !os.IsNotExist(err) {
		t.Fatal("orphan file not removed")
	}
	// Re-create the orphan to verify Open performs the same reconciliation.
	if err := os.WriteFile(orphan, make([]byte, 40), 0o644); err != nil {
		t.Fatal(err)
	}

	r2, err := Open(dir, Options{ReaperInterval: 10 * time.Millisecond})
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	st := r2.Stats()
	if st.ActiveSegments != 2 || st.RetiredSegments != 1 || st.OrphansSwept != 1 {
		t.Fatalf("reopened stats wrong: %+v", st)
	}

	drainQueue(t, r2, 2*time.Second)
	if _, err := os.Stat(segmentPath(dir, live[0])); !os.IsNotExist(err) {
		t.Fatal("journaled segment file remains")
	}
	if err := r2.Close(); err != nil {
		t.Fatal(err)
	}

	r3, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	if st := r3.Stats(); st.ActiveSegments != 2 || st.RetiredSegments != 0 {
		t.Fatalf("clean reopen stats wrong: %+v", st)
	}
	if err := r3.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestMissingLiveSegmentReported(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	s1, err := r.CreateSegment()
	if err != nil {
		t.Fatal(err)
	}
	s2, err := r.CreateSegment()
	if err != nil {
		t.Fatal(err)
	}
	if err := r.Close(); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(segmentPath(dir, s1.ID())); err != nil {
		t.Fatal(err)
	}

	report, err := SweepDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	if len(report.Missing) != 1 || report.Missing[0] != s1.ID() ||
		len(report.Live) != 1 || report.Live[0] != s2.ID() {
		t.Fatalf("missing report wrong: %+v", report)
	}
	r2, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	if st := r2.Stats(); st.MissingSegments != 1 || st.ActiveSegments != 1 {
		t.Fatalf("missing stats wrong: %+v", st)
	}
	if err := r2.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestCrashDuringRetireReconciles(t *testing.T) {
	dir := t.TempDir()
	r, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	s1, err := r.CreateSegment()
	if err != nil {
		t.Fatal(err)
	}
	fillSegment(t, s1, 24)
	s2, err := r.CreateSegment()
	if err != nil {
		t.Fatal(err)
	}
	fillSegment(t, s2, 24)
	if err := r.Retire(s1.ID()); err != nil {
		t.Fatal(err)
	}
	r.closeNoReap = true
	if err := r.Close(); err != nil {
		t.Fatal(err)
	}
	// Simulate a crash after the file was unlinked but before the journal
	// entry was rewritten away.
	if err := os.Remove(segmentPath(dir, s1.ID())); err != nil {
		t.Fatal(err)
	}

	report, err := SweepDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	if len(report.PendingDeletes) != 0 {
		t.Fatalf("stale journal entry not dropped: %+v", report)
	}
	r2, err := Open(dir, Options{})
	if err != nil {
		t.Fatal(err)
	}
	if st := r2.Stats(); st.RetiredSegments != 0 || st.ActiveSegments != 1 {
		t.Fatalf("post-crash stats wrong: %+v", st)
	}
	if err := r2.Close(); err != nil {
		t.Fatal(err)
	}
}
