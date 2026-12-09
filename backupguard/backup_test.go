package backupguard

import (
	"context"
	"errors"
	"testing"
)

type oneShotFaultSink struct {
	inner           *MemorySink
	failSeq         uint64
	storeBeforeFail bool
}

func (s *oneShotFaultSink) WriteSegment(ctx context.Context, segment Segment) error {
	if segment.Seq == s.failSeq {
		if s.storeBeforeFail {
			_ = s.inner.WriteSegment(ctx, segment)
		}
		return ErrSinkDisconnected
	}
	return s.inner.WriteSegment(ctx, segment)
}

func publishSegments(t *testing.T, log *SegmentLog, count uint64) {
	t.Helper()
	for seq := uint64(1); seq <= count; seq++ {
		payload := []byte("log-record-")
		payload = appendUint64(payload, seq)
		if _, err := log.Publish(payload); err != nil {
			t.Fatalf("publish seq %d: %v", seq, err)
		}
	}
}

func appendUint64(dst []byte, value uint64) []byte {
	var buffer [20]byte
	index := len(buffer)
	if value == 0 {
		index--
		buffer[index] = '0'
	}
	for value > 0 {
		index--
		buffer[index] = byte('0' + value%10)
		value /= 10
	}
	return append(dst, buffer[index:]...)
}

func mustCheckpointAt(t *testing.T, log *SegmentLog, seq uint64) Checkpoint {
	t.Helper()
	if seq == 0 {
		return InitialCheckpoint()
	}
	segment, err := log.GetSegment(seq)
	if err != nil {
		t.Fatalf("get checkpoint segment %d: %v", seq, err)
	}
	checkpoint := Checkpoint{NextSeq: seq + 1, LastSeq: seq, LastHash: segment.Hash}
	if err := checkpoint.Validate(); err != nil {
		t.Fatalf("invalid helper checkpoint: %v", err)
	}
	return checkpoint
}

func TestBackupResumeFromDurableCheckpointAnchor(t *testing.T) {
	ctx := context.Background()
	log := NewSegmentLog()
	publishSegments(t, log, 6)

	registry := NewRegistry()
	store := NewMemoryCheckpointStore()
	remote := NewMemorySink()
	manager := NewManager(log, registry, store)
	session, err := manager.OpenSession(ctx, "resume")
	if err != nil {
		t.Fatal(err)
	}

	faulty := &oneShotFaultSink{inner: remote, failSeq: 3, storeBeforeFail: true}
	_, err = session.Run(ctx, faulty, RunOptions{})
	if !errors.Is(err, ErrSinkDisconnected) {
		t.Fatalf("first Run error = %v, want ErrSinkDisconnected", err)
	}
	if got := session.Checkpoint().LastSeq; got != 2 {
		t.Fatalf("checkpoint after fault = last_seq %d, want 2", got)
	}
	saved, err := store.LoadCheckpoint(ctx, "resume")
	if err != nil {
		t.Fatalf("load durable checkpoint: %v", err)
	}
	if saved.LastSeq != 2 || saved.LastHash != session.Checkpoint().LastHash {
		t.Fatalf("durable checkpoint = %+v", saved)
	}
	if remote.Len() != 3 {
		t.Fatalf("remote retained %d segments after fault, want 3", remote.Len())
	}
	if err := session.Close(); err != nil {
		t.Fatal(err)
	}

	restartedManager := NewManager(log, registry, store)
	restarted, err := restartedManager.OpenSession(ctx, "resume")
	if err != nil {
		t.Fatalf("reopen resumed cursor: %v", err)
	}
	report, err := restarted.Run(ctx, remote, RunOptions{})
	if !errors.Is(err, ErrCaughtUp) {
		t.Fatalf("resume Run error = %v, want ErrCaughtUp; report=%+v", err, report)
	}
	if report.FirstSeq != 3 || report.LastSeq != 6 || report.Segments != 4 {
		t.Fatalf("resume report = %+v, want first=3 last=6 segments=4", report)
	}
	if err := remote.VerifyContiguous(6); err != nil {
		t.Fatalf("resumed replica has a hole or bad chain: %v", err)
	}
	finalCheckpoint, _ := store.LoadCheckpoint(ctx, "resume")
	if finalCheckpoint.LastSeq != 6 {
		t.Fatalf("final checkpoint = %+v", finalCheckpoint)
	}
	if err := restarted.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestSafeTruncationPreservesUnconfirmedBackupRange(t *testing.T) {
	ctx := context.Background()
	log := NewSegmentLog()
	publishSegments(t, log, 10)

	registry := NewRegistry()
	store := NewMemoryCheckpointStore()
	remote := NewMemorySink()
	manager := NewManager(log, registry, store)
	session, err := manager.OpenSession(ctx, "retention")
	if err != nil {
		t.Fatal(err)
	}
	truncator := NewTruncator(registry, log)

	report, err := truncator.Truncate()
	if err != nil {
		t.Fatal(err)
	}
	if report.Through != 0 || len(report.Deleted) != 0 {
		t.Fatalf("initial truncation = %+v, want no deletion", report)
	}

	batch, err := session.Run(ctx, remote, RunOptions{MaxSegments: 4})
	if err != nil {
		t.Fatalf("first backup batch: %v", err)
	}
	if batch.LastSeq != 4 || batch.Segments != 4 {
		t.Fatalf("batch report = %+v", batch)
	}

	report, err = truncator.Truncate()
	if err != nil {
		t.Fatal(err)
	}
	if report.Through != 4 || len(report.Deleted) != 4 {
		t.Fatalf("truncation after checkpoint 4 = %+v", report)
	}
	if log.Len() != 6 {
		t.Fatalf("retained segments = %d, want 6", log.Len())
	}
	if _, err := log.GetSegment(5); err != nil {
		t.Fatal("segment 5 was deleted before backup confirmed it")
	}
	if _, err := log.GetSegment(4); !errors.Is(err, ErrSegmentNotFound) {
		t.Fatal("confirmed segment 4 was not deleted")
	}

	rest, err := session.Run(ctx, remote, RunOptions{})
	if !errors.Is(err, ErrCaughtUp) {
		t.Fatalf("final Run error = %v, want ErrCaughtUp", err)
	}
	if rest.LastSeq != 10 || rest.Segments != 6 {
		t.Fatalf("rest report = %+v", rest)
	}
	if err := remote.VerifyContiguous(10); err != nil {
		t.Fatalf("backup after concurrent-safe truncation incomplete: %v", err)
	}

	final, err := truncator.Truncate()
	if err != nil {
		t.Fatal(err)
	}
	if final.Through != 10 || len(final.Deleted) != 6 {
		t.Fatalf("final truncation = %+v, want deleting sequences 5..10", final)
	}
	if log.Len() != 0 {
		t.Fatalf("log retained %d segments after final truncation", log.Len())
	}
	if err := session.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestTruncatorKeepsMinimumAcrossCursors(t *testing.T) {
	log := NewSegmentLog()
	publishSegments(t, log, 10)
	registry := NewRegistry()
	truncator := NewTruncator(registry, log)

	firstCheckpoint := mustCheckpointAt(t, log, 5)
	first, err := registry.Register("first", firstCheckpoint)
	if err != nil {
		t.Fatal(err)
	}
	secondCheckpoint := mustCheckpointAt(t, log, 10)
	if _, err := registry.Register("second", secondCheckpoint); err != nil {
		t.Fatal(err)
	}

	report, err := truncator.Truncate()
	if err != nil {
		t.Fatal(err)
	}
	if report.Through != 5 || len(report.Deleted) != 5 {
		t.Fatalf("first multi-cursor truncation = %+v", report)
	}

	current := firstCheckpoint
	for seq := uint64(6); seq <= 8; seq++ {
		segment, err := log.GetSegment(seq)
		if err != nil {
			t.Fatal(err)
		}
		current, err = current.After(segment)
		if err != nil {
			t.Fatal(err)
		}
		if err := first.Confirm(current); err != nil {
			t.Fatal(err)
		}
	}
	report, err = truncator.Truncate()
	if err != nil {
		t.Fatal(err)
	}
	if report.Through != 8 || len(report.Deleted) != 3 {
		t.Fatalf("second multi-cursor truncation = %+v, want through 8 deleting 3", report)
	}
	if log.Len() != 2 {
		t.Fatalf("retained = %d, want segments 9 and 10", log.Len())
	}

	if !registry.Unregister("first") {
		t.Fatal("unregister first failed")
	}
	report, err = truncator.Truncate()
	if err != nil {
		t.Fatal(err)
	}
	if report.Through != 10 || len(report.Deleted) != 2 {
		t.Fatalf("final multi-cursor truncation = %+v", report)
	}
}

func TestRunRejectsWrongResumeAnchor(t *testing.T) {
	ctx := context.Background()
	log := NewSegmentLog()
	publishSegments(t, log, 2)
	store := NewMemoryCheckpointStore()
	badAnchor := Checkpoint{NextSeq: 2, LastSeq: 1, LastHash: Hash{0xaa}}
	if err := store.SaveCheckpoint(ctx, "bad-anchor", badAnchor); err != nil {
		t.Fatal(err)
	}

	session, err := NewManager(log, NewRegistry(), store).OpenSession(ctx, "bad-anchor")
	if err != nil {
		t.Fatal(err)
	}
	defer session.Close()

	_, err = session.Run(ctx, NewMemorySink(), RunOptions{})
	if !errors.Is(err, ErrAnchorMismatch) {
		t.Fatalf("Run error = %v, want ErrAnchorMismatch", err)
	}
}
