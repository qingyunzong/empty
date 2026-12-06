package logstream_test

import (
	"testing"
	"time"

	"prescreen.local/ps-e725b52731/logstream"
)

func TestDirectionEnumAliases(t *testing.T) {
	if logstream.FORWARD != logstream.Forward || logstream.FORWARD.String() != "FORWARD" {
		t.Fatalf("FORWARD alias invalid: %+v", logstream.FORWARD)
	}
	if logstream.BACKWARD != logstream.Backward || logstream.BACKWARD.String() != "BACKWARD" {
		t.Fatalf("BACKWARD alias invalid: %+v", logstream.BACKWARD)
	}
}

func TestDeduplicationAcrossHeadAndChunksWithPagination(t *testing.T) {
	clock := testBaseTime
	engine := newTestEngine(t, deterministicConfig(&clock))
	labels := logstream.Labels{"app": "dedupe"}

	first := testBaseTime
	second := testBaseTime.Add(time.Second)
	third := testBaseTime.Add(2 * time.Second)

	mustAppend(t, engine, labels, first, "same-line")
	mustAppend(t, engine, labels, second, "other-line")
	if _, err := engine.CutStream(labels); err != nil {
		t.Fatal(err)
	}

	// Exact same stream/timestamp/content crosses the sealed chunk/head boundary.
	mustAppend(t, engine, labels, first, "same-line")
	mustAppend(t, engine, labels, third, "third-line")

	forward := mustCollectQuery(t, engine, logstream.QueryOptions{Direction: logstream.Forward})
	wantForward := []logstream.Entry{
		{Timestamp: first, Line: "same-line"},
		{Timestamp: second, Line: "other-line"},
		{Timestamp: third, Line: "third-line"},
	}
	assertEntrySequence(t, forward, wantForward)

	backward := mustCollectQuery(t, engine, logstream.QueryOptions{Direction: logstream.Backward})
	wantBackward := []logstream.Entry{
		{Timestamp: third, Line: "third-line"},
		{Timestamp: second, Line: "other-line"},
		{Timestamp: first, Line: "same-line"},
	}
	assertEntrySequence(t, backward, wantBackward)

	withoutDedupe := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction:     logstream.Forward,
		DisableDedupe: true,
	})
	if len(withoutDedupe) != 4 {
		t.Fatalf("DisableDedupe count = %d, want 4 writes", len(withoutDedupe))
	}
	sameCount := 0
	for _, entry := range withoutDedupe {
		if entry.Line == "same-line" {
			sameCount++
		}
	}
	if sameCount != 2 {
		t.Fatalf("duplicate same-line count = %d, want 2", sameCount)
	}

	firstPage := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction: logstream.Forward,
		Limit:     1,
	})
	assertEntrySequence(t, firstPage, wantForward[:1])

	backwardPage := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction: logstream.Backward,
		Limit:     2,
	})
	assertEntrySequence(t, backwardPage, wantBackward[:2])

	middlePage := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction: logstream.Forward,
		Offset:    1,
		Limit:     1,
	})
	assertEntrySequence(t, middlePage, wantForward[1:2])

	rangeEntries := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction: logstream.Forward,
		Start:     first,
		End:       second,
	})
	assertEntrySequence(t, rangeEntries, wantForward[:2])
}

func TestQueryValidationAndUnknownStream(t *testing.T) {
	engine := newTestEngine(t, logstream.Config{})

	iterator, err := engine.Query(logstream.QueryOptions{Direction: logstream.Direction(99)})
	if err == nil {
		_ = iterator.Close()
		t.Fatal("expected unknown direction error")
	}

	_, err = engine.Query(logstream.QueryOptions{
		Start: testBaseTime.Add(time.Second),
		End:   testBaseTime,
	})
	if err == nil {
		t.Fatal("expected reversed time range error")
	}

	iterator, err = engine.QueryLabels(logstream.Labels{"missing": "stream"}, logstream.QueryOptions{})
	if err != nil {
		t.Fatalf("unknown stream query should be empty, got error: %v", err)
	}
	entries, err := logstream.Collect(iterator)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 0 {
		t.Fatalf("unknown stream returned %d entries", len(entries))
	}
}
