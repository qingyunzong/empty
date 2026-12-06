package logstream_test

import (
	"errors"
	"fmt"
	"testing"
	"time"

	"prescreen.local/ps-e725b52731/logstream"
)

func TestSameStreamMultipleChunksCrossBoundaryOutOfOrder(t *testing.T) {
	clock := testBaseTime
	config := deterministicConfig(&clock)
	config.MaxUnorderedWindow = 30 * time.Second
	engine := newTestEngine(t, config)
	labels := logstream.Labels{"app": "cross-boundary", "env": "test"}
	fingerprint := labels.Fingerprint()

	table := make([]tableRecord, 0, 16)
	write := func(timestamp time.Time, line string) {
		t.Helper()
		mustAppend(t, engine, labels, timestamp, line)
		table = append(table, tableRecord{fingerprint: fingerprint, entry: logstream.Entry{
			Timestamp: timestamp,
			Line:      line,
		}})
	}

	for i := 0; i < 10; i++ {
		write(testBaseTime.Add(time.Duration(100+i)*time.Second), fmt.Sprintf("base-%02d", i))
	}
	firstChunk, err := engine.CutStream(labels)
	if err != nil {
		t.Fatalf("CutStream first boundary failed: %v", err)
	}
	if firstChunk.LineCount != 10 || firstChunk.Reason != logstream.CutManual {
		t.Fatalf("first chunk = lines=%d reason=%q", firstChunk.LineCount, firstChunk.Reason)
	}
	if !firstChunk.Start.Equal(testBaseTime.Add(100*time.Second)) ||
		!firstChunk.End.Equal(testBaseTime.Add(109*time.Second)) {
		t.Fatalf("first chunk range = [%s, %s]", firstChunk.Start, firstChunk.End)
	}

	// These writes arrive after the first chunk is sealed but belong to its
	// time interval. They are accepted into the new head and create overlap.
	write(testBaseTime.Add(105*time.Second), "late-105")
	write(testBaseTime.Add(102*time.Second), "late-102")
	write(testBaseTime.Add(108*time.Second), "late-108")
	secondChunk, err := engine.CutStream(labels)
	if err != nil {
		t.Fatalf("CutStream second boundary failed: %v", err)
	}
	if secondChunk.LineCount != 3 || secondChunk.Reason != logstream.CutManual {
		t.Fatalf("second chunk = lines=%d reason=%q", secondChunk.LineCount, secondChunk.Reason)
	}
	if !secondChunk.Start.Equal(testBaseTime.Add(102*time.Second)) ||
		!secondChunk.End.Equal(testBaseTime.Add(108*time.Second)) {
		t.Fatalf("second chunk range = [%s, %s]", secondChunk.Start, secondChunk.End)
	}

	// Advance the newest observed timestamp so the next old write is governed
	// by the finite OOO window even though it is after the sealed watermark.
	write(testBaseTime.Add(200*time.Second), "newer-200")

	_, err = engine.Append(labels, logstream.Entry{
		Timestamp: testBaseTime.Add(160 * time.Second),
		Line:      "outside-ooo-window",
	})
	if !errors.Is(err, logstream.ErrOutOfOrder) {
		t.Fatalf("expected ErrOutOfOrder for 40s lag with 30s window, got %v", err)
	}

	_, err = engine.Append(labels, logstream.Entry{
		Timestamp: testBaseTime.Add(99 * time.Second),
		Line:      "before-oldest-watermark",
	})
	if !errors.Is(err, logstream.ErrTooOld) {
		t.Fatalf("expected ErrTooOld before sealed minimum watermark, got %v", err)
	}

	forward := mustCollectQuery(t, engine, logstream.QueryOptions{Direction: logstream.Forward})
	wantForward := sortTable(table, logstream.Forward, true)
	assertEntrySequence(t, forward, wantForward)
	if len(forward) != 14 {
		t.Fatalf("forward count = %d, want 14 accepted records", len(forward))
	}

	backward := mustCollectQuery(t, engine, logstream.QueryOptions{Direction: logstream.Backward})
	wantBackward := sortTable(table, logstream.Backward, true)
	assertEntrySequence(t, backward, wantBackward)

	rangeStart := testBaseTime.Add(102 * time.Second)
	rangeEnd := testBaseTime.Add(108 * time.Second)
	ranged := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction: logstream.Forward,
		Start:     rangeStart,
		End:       rangeEnd,
	})
	wantRanged := sortTable(recordsInRange(table, rangeStart, rangeEnd), logstream.Forward, true)
	assertEntrySequence(t, ranged, wantRanged)
	if len(ranged) != 10 {
		t.Fatalf("inclusive overlapping range count = %d, want 10", len(ranged))
	}

	stream, err := engine.Stream(labels)
	if err != nil {
		t.Fatal(err)
	}
	if chunks := stream.Chunks(); len(chunks) != 2 {
		t.Fatalf("sealed chunks = %d, want 2", len(chunks))
	}
	store, ok := engine.Config().ObjectStore.(*logstream.MemoryObjectStore)
	if !ok {
		t.Fatalf("object store type = %T, want *MemoryObjectStore", engine.Config().ObjectStore)
	}
	if keys := store.Keys(); len(keys) != 2 {
		t.Fatalf("object store keys = %v, want exactly 2 chunk objects", keys)
	}
}
