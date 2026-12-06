package logstream_test

import (
	"fmt"
	"math/rand"
	"testing"
	"time"

	"prescreen.local/ps-e725b52731/logstream"
)

func TestCutOnTargetCompressedSize(t *testing.T) {
	clock := testBaseTime
	config := deterministicConfig(&clock)
	config.MaxChunkCompressedBytes = 2048
	engine := newTestEngine(t, config)
	labels := logstream.Labels{"app": "size-cut"}
	rng := rand.New(rand.NewSource(20261207))

	var firstCut *logstream.Chunk
	for i := 0; i < 30; i++ {
		line := randomLine(rng, 512)
		result := mustAppend(t, engine, labels, testBaseTime.Add(time.Duration(i)*time.Second), line)
		if firstCut == nil && result.Cut() != nil {
			firstCut = result.Cut()
		}
	}

	if firstCut == nil {
		t.Fatal("no size-triggered chunk cut occurred")
	}
	if firstCut.Reason != logstream.CutSize {
		t.Fatalf("first cut reason = %q, want %q", firstCut.Reason, logstream.CutSize)
	}
	if firstCut.LineCount < 2 {
		t.Fatalf("size cut should contain multiple buffered lines, got %d", firstCut.LineCount)
	}
	if firstCut.CompressedBytes <= 0 {
		t.Fatal("size-cut chunk has no compressed bytes")
	}

	stream, err := engine.Stream(labels)
	if err != nil {
		t.Fatal(err)
	}
	chunks := stream.Chunks()
	if len(chunks) < 2 {
		t.Fatalf("chunk count = %d, want at least 2", len(chunks))
	}
	for i, chunk := range chunks {
		if chunk.Reason != logstream.CutSize {
			t.Fatalf("chunk %d reason = %q, want %q", i, chunk.Reason, logstream.CutSize)
		}
	}

	stats := stream.Stats()
	if stats.SealedLines+stats.ActiveLines != 30 {
		t.Fatalf("line accounting lost or duplicated: sealed=%d active=%d total=%d",
			stats.SealedLines, stats.ActiveLines, stats.SealedLines+stats.ActiveLines)
	}
	if stats.SealedRawBytes+stats.ActiveRawBytes != 30*512 {
		t.Fatalf("raw byte accounting = %d, want %d",
			stats.SealedRawBytes+stats.ActiveRawBytes, 30*512)
	}
}

func TestCutOnMaxChunkAgeSpan(t *testing.T) {
	clock := testBaseTime
	config := deterministicConfig(&clock)
	config.MaxChunkAge = 10 * time.Second
	engine := newTestEngine(t, config)
	labels := logstream.Labels{"app": "age-cut"}

	var ageChunk *logstream.Chunk
	for i := 0; i < 12; i++ {
		result := mustAppend(t, engine, labels,
			testBaseTime.Add(time.Duration(i)*time.Second),
			formatAgeLine(i))
		if chunk := result.Cut(); chunk != nil {
			ageChunk = chunk
			break
		}
	}

	if ageChunk == nil {
		t.Fatal("no max_chunk_age cut occurred")
	}
	if ageChunk.Reason != logstream.CutMaxAge {
		t.Fatalf("cut reason = %q, want %q", ageChunk.Reason, logstream.CutMaxAge)
	}
	if ageChunk.LineCount != 11 {
		t.Fatalf("age chunk line count = %d, want 11 (timestamps 0s..10s)", ageChunk.LineCount)
	}
	if !ageChunk.Start.Equal(testBaseTime) {
		t.Fatalf("start = %s, want %s", ageChunk.Start, testBaseTime)
	}
	wantEnd := testBaseTime.Add(10 * time.Second)
	if !ageChunk.End.Equal(wantEnd) {
		t.Fatalf("end = %s, want %s", ageChunk.End, wantEnd)
	}
	if ageChunk.End.Sub(ageChunk.Start) < 10*time.Second {
		t.Fatalf("span = %s, want at least 10s", ageChunk.End.Sub(ageChunk.Start))
	}

	// The replacement head immediately accepts the next record without a gap.
	mustAppend(t, engine, labels, testBaseTime.Add(11*time.Second), "after-age-cut")
	entries := mustCollectQuery(t, engine, logstream.QueryOptions{Direction: logstream.Forward})
	if len(entries) != 12 {
		t.Fatalf("after age cut query count = %d, want 12", len(entries))
	}
	if entries[len(entries)-1].Line != "after-age-cut" {
		t.Fatalf("new head record was not appended seamlessly: %+v", entries[len(entries)-1])
	}
}

func TestCutOnChunkIdlePeriod(t *testing.T) {
	clock := testBaseTime
	config := deterministicConfig(&clock)
	config.ChunkIdlePeriod = 5 * time.Second
	engine := newTestEngine(t, config)
	labels := logstream.Labels{"app": "idle-cut"}

	mustAppend(t, engine, labels, testBaseTime, "idle-0")
	mustAppend(t, engine, labels, testBaseTime.Add(time.Second), "idle-1")

	clock = clock.Add(6 * time.Second)
	cuts, err := engine.Tick()
	if err != nil {
		t.Fatalf("Tick failed: %v", err)
	}
	if len(cuts) != 1 {
		t.Fatalf("idle Tick cuts = %d, want 1", len(cuts))
	}
	if cuts[0].Reason != logstream.CutIdle {
		t.Fatalf("idle cut reason = %q, want %q", cuts[0].Reason, logstream.CutIdle)
	}
	if cuts[0].LineCount != 2 || !cuts[0].End.Equal(testBaseTime.Add(time.Second)) {
		t.Fatalf("idle chunk = %+v", cuts[0])
	}

	clock = clock.Add(time.Second)
	mustAppend(t, engine, labels, clock, "after-idle")
	manualCuts, err := engine.CutAll()
	if err != nil {
		t.Fatalf("CutAll failed: %v", err)
	}
	if len(manualCuts) != 1 || manualCuts[0].Reason != logstream.CutManual {
		t.Fatalf("CutAll cuts = %+v", manualCuts)
	}

	entries := mustCollectQuery(t, engine, logstream.QueryOptions{Direction: logstream.Forward})
	want := []logstream.Entry{
		{Timestamp: testBaseTime, Line: "idle-0"},
		{Timestamp: testBaseTime.Add(time.Second), Line: "idle-1"},
		{Timestamp: clock, Line: "after-idle"},
	}
	assertEntrySequence(t, entries, want)
}

func formatAgeLine(i int) string {
	return fmt.Sprintf("age-line-%02d", i)
}
