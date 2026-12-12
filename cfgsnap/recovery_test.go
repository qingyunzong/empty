package cfgsnap

import (
	"fmt"
	"os"
	"testing"
)

func TestRestartReplaysLog(t *testing.T) {
	s, dir := testStore(t)
	for i := 1; i <= 5; i++ {
		mustCommit(t, s, []Entry{{
			Namespace: "ns",
			Key:       fmt.Sprintf("k%d", i),
			Value:     []byte(fmt.Sprintf("v%d", i)),
		}})
	}
	mustCommit(t, s, []Entry{
		{Namespace: "ns", Key: "k2", Value: []byte("v2-updated")},
		{Namespace: "other", Key: "ok", Value: []byte("ov")},
	})
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer s2.Close()

	if rev, _ := s2.CurrentRevision(); rev != 6 {
		t.Fatalf("head after restart = %d, want 6", rev)
	}
	if got := mustValue(t, s2, "ns", "k2", 0); got != "v2-updated" {
		t.Fatalf("k2 after restart = %q", got)
	}
	if got := mustValue(t, s2, "ns", "k2", 2); got != "v2" {
		t.Fatalf("k2@2 after restart = %q, want v2", got)
	}
	snap, _ := s2.SnapshotAt("ns", 3)
	if len(snap) != 3 {
		t.Fatalf("snapshot@3 size = %d, want 3", len(snap))
	}

	// Revisions keep advancing monotonically across restarts.
	r7 := mustCommit(t, s2, []Entry{{Namespace: "ns", Key: "k7", Value: []byte("v7")}})
	if r7 != 7 {
		t.Fatalf("revision after restart = %d, want 7", r7)
	}
}

func TestEveryRevisionTraceableAfterRestart(t *testing.T) {
	s, dir := testStore(t)

	// Build a deterministic history where each revision mutates several keys
	// across two namespaces, so every (revision, key) has an expected value.
	const revisions = 40
	for r := 1; r <= revisions; r++ {
		batch := []Entry{
			{Namespace: "ns1", Key: "hot", Value: []byte(fmt.Sprintf("ns1-hot-r%d", r))},
			{Namespace: "ns2", Key: "hot", Value: []byte(fmt.Sprintf("ns2-hot-r%d", r))},
		}
		if r%3 == 0 {
			batch = append(batch, Entry{
				Namespace: "ns1",
				Key:       fmt.Sprintf("cold-%d", r),
				Value:     []byte(fmt.Sprintf("c-r%d", r)),
			})
		}
		if r%5 == 0 {
			batch = append(batch, Entry{Namespace: "ns1", Key: "gone", Delete: true})
		}
		mustCommit(t, s, batch)
	}
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer s2.Close()

	// Every revision must be individually addressable and immutable after
	// restart, including points long before the head.
	for r := uint64(1); r <= revisions; r++ {
		if got := mustValue(t, s2, "ns1", "hot", r); got != fmt.Sprintf("ns1-hot-r%d", r) {
			t.Fatalf("ns1/hot@%d = %q", r, got)
		}
		if got := mustValue(t, s2, "ns2", "hot", r); got != fmt.Sprintf("ns2-hot-r%d", r) {
			t.Fatalf("ns2/hot@%d = %q", r, got)
		}
		snap, err := s2.SnapshotAt("ns1", r)
		if err != nil {
			t.Fatalf("snapshot ns1@%d: %v", r, err)
		}
		if len(snap) == 0 {
			t.Fatalf("empty snapshot at revision %d", r)
		}
	}

	// A key written at one specific revision is readable at that revision and
	// absent at the revision immediately before it.
	target := uint64(9) // divisible by 3 -> cold-9 exists from r9 onward
	if got := mustValue(t, s2, "ns1", "cold-9", target); got != "c-r9" {
		t.Fatalf("cold-9@%d = %q, want c-r9", target, got)
	}
	if _, ok, _ := s2.Get("ns1", "cold-9", target-1); ok {
		t.Fatal("cold-9 must not exist before its introducing revision")
	}
}

func TestTornTailRecovery(t *testing.T) {
	s, dir := testStore(t, WithoutSync())
	for i := 0; i < 4; i++ {
		mustCommit(t, s, []Entry{{
			Namespace: "ns", Key: "k", Value: []byte(fmt.Sprintf("value-%d", i)),
		}})
	}
	if err := s.wal.commitPoint(); err != nil {
		t.Fatalf("flush: %v", err)
	}

	segments, err := readSegments(dir)
	if err != nil {
		t.Fatalf("segments: %v", err)
	}
	last := segments[len(segments)-1]
	info, _ := os.Stat(last)

	// Append a partial, uncommitted frame that no crash could ever complete.
	f, err := os.OpenFile(last, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatalf("open segment: %v", err)
	}
	if _, err := f.Write([]byte{0x00, 0x00, 0x01, 0x00, 0xde, 0xad}); err != nil {
		t.Fatalf("tear write: %v", err)
	}
	if err := f.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen after torn write: %v", err)
	}
	defer s2.Close()

	if rev, _ := s2.CurrentRevision(); rev != 4 {
		t.Fatalf("head after torn recovery = %d, want 4", rev)
	}
	if got := mustValue(t, s2, "ns", "k", 0); got != "value-3" {
		t.Fatalf("value after torn recovery = %q, want value-3", got)
	}

	// The torn bytes were physically truncated, not merely skipped.
	info2, _ := os.Stat(last)
	if info2.Size() != info.Size() {
		t.Fatalf("segment size = %d, want truncated to %d", info2.Size(), info.Size())
	}

	r5 := mustCommit(t, s2, []Entry{{Namespace: "ns", Key: "k", Value: []byte("value-4")}})
	if r5 != 5 {
		t.Fatalf("post-recovery revision = %d, want 5", r5)
	}
}

func TestCorruptSealedSegmentRejected(t *testing.T) {
	s, dir := testStore(t, WithoutSync())
	for i := 0; i < 3; i++ {
		mustCommit(t, s, []Entry{{
			Namespace: "ns", Key: "k", Value: []byte(fmt.Sprintf("v%d", i)),
		}})
	}
	// Force a segment rollover so corruption lands in a non-final segment.
	if err := s.wal.rotate(); err != nil {
		t.Fatalf("rotate: %v", err)
	}
	mustCommit(t, s, []Entry{{Namespace: "ns", Key: "k2", Value: []byte("x")}})
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	segments, err := readSegments(dir)
	if err != nil {
		t.Fatalf("segments: %v", err)
	}
	if len(segments) < 2 {
		t.Fatalf("expected >= 2 segments, got %d", len(segments))
	}
	first := segments[0]
	info, _ := os.Stat(first)
	f, err := os.OpenFile(first, os.O_WRONLY, 0o644)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	if _, err := f.WriteAt([]byte{0xff, 0xee}, info.Size()-2); err != nil {
		t.Fatalf("corrupt: %v", err)
	}
	f.Close()

	if _, err := Open(dir); err == nil {
		t.Fatal("reopen on corrupt sealed segment must fail")
	}
}

func TestBatchSpanningSegments(t *testing.T) {
	// Shrink the segment budget so one batch spans several segments.
	oldBudget := walSegmentBytes
	walSegmentBytes = 32 << 10
	t.Cleanup(func() { walSegmentBytes = oldBudget })

	s, dir := testStore(t, WithoutSync())

	// Commit a batch large enough to roll over mid-batch.
	big := make([]Entry, 2000)
	for i := range big {
		big[i] = Entry{
			Namespace: "bulk",
			Key:       fmt.Sprintf("k-%05d", i),
			Value:     []byte(fmt.Sprintf("value-%05d", i)),
		}
	}
	rev1 := mustCommit(t, s, big)
	if rev1 != 1 {
		t.Fatalf("rev = %d, want 1", rev1)
	}

	// Append entry frames for a second, never-committed batch that itself
	// spans segment boundaries. This is exactly the state of a crash between
	// logging entries and logging the commit frame.
	uncommitted := make([]Entry, 800)
	for i := range uncommitted {
		uncommitted[i] = Entry{
			Namespace: "bulk2",
			Key:       fmt.Sprintf("p%05d", i),
			Value:     []byte("pending"),
		}
	}
	for _, e := range uncommitted {
		payload, err := encodeEntry(2, e)
		if err != nil {
			t.Fatalf("encode: %v", err)
		}
		if err := s.wal.append(recEntry, payload); err != nil {
			t.Fatalf("append uncommitted: %v", err)
		}
	}
	if err := s.wal.commitPoint(); err != nil {
		t.Fatalf("flush: %v", err)
	}
	segmentsAfter, _ := readSegments(dir)
	if len(segmentsAfter) < 2 {
		t.Fatalf("expected spanning segments, got %d", len(segmentsAfter))
	}
	if err := s.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer s2.Close()
	head, _ := s2.CurrentRevision()
	if head != 1 {
		t.Fatalf("head = %d, want 1 (uncommitted spanning batch must be dropped)", head)
	}
	snap, err := s2.SnapshotAt("bulk", 1)
	if err != nil {
		t.Fatalf("snapshot: %v", err)
	}
	if len(snap) != 2000 {
		t.Fatalf("bulk keys = %d, want 2000", len(snap))
	}
	if dangling, _ := s2.SnapshotAt("bulk2", 1); len(dangling) != 0 {
		t.Fatalf("uncommitted namespace leaked: %d keys", len(dangling))
	}
	next := mustCommit(t, s2, []Entry{{Namespace: "ns", Key: "k", Value: []byte("v")}})
	if next != 2 {
		t.Fatalf("next revision = %d, want 2", next)
	}
}
