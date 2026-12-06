package logstream_test

import (
	"fmt"
	"testing"
	"time"

	"prescreen.local/ps-e725b52731/logstream"
)

func TestMultiStreamMergeMatchesSingleTableSort(t *testing.T) {
	clock := testBaseTime
	engine := newTestEngine(t, deterministicConfig(&clock))
	apps := []string{"alpha", "beta", "gamma", "delta"}
	records := make([]tableRecord, 0, 4*161+4)

	for _, app := range apps {
		labels := logstream.Labels{"app": app, "env": "merge-consistency"}
		fingerprint := labels.Fingerprint()

		write := func(timestamp time.Time, line string) {
			t.Helper()
			mustAppend(t, engine, labels, timestamp, line)
			records = append(records, tableRecord{
				fingerprint: fingerprint,
				entry:       logstream.Entry{Timestamp: timestamp, Line: line},
			})
		}
		cut := func() {
			t.Helper()
			chunk, err := engine.CutStream(labels)
			if err != nil {
				t.Fatalf("CutStream for %s failed: %v", app, err)
			}
			if chunk == nil {
				t.Fatalf("CutStream for %s returned nil chunk", app)
			}
		}
		uniqLine := func(i int) string { return fmt.Sprintf("uniq-%s-%04d", app, i) }
		oooLine := func(i int) string { return fmt.Sprintf("ooo-%s-%04d", app, i) }
		at := func(seconds int) time.Time { return testBaseTime.Add(time.Duration(seconds) * time.Second) }

		// Chunk A: canonical first range 0..39.
		for i := 0; i < 40; i++ {
			write(at(i), uniqLine(i))
		}
		cut()

		// Chunk B: new range 40..79 arrives first, then distinct cross-boundary
		// OOO records for timestamps 30..39 overlap Chunk A.
		for i := 40; i < 80; i++ {
			write(at(i), uniqLine(i))
		}
		for i := 30; i < 40; i++ {
			write(at(i), oooLine(i))
		}
		cut()

		// Chunk C: new range 80..119 plus exact duplicates of A records 35..39.
		for i := 80; i < 120; i++ {
			write(at(i), uniqLine(i))
		}
		for i := 35; i < 40; i++ {
			write(at(i), uniqLine(i))
		}
		cut()

		// Active Head: new range 120..139, exact duplicates of B OOO records
		// 35..39, and a shared identical line/timestamp across all streams.
		for i := 120; i < 140; i++ {
			write(at(i), uniqLine(i))
		}
		for i := 35; i < 40; i++ {
			write(at(i), oooLine(i))
		}
		write(at(10), "shared-heartbeat")

		stream, err := engine.StreamByFingerprint(fingerprint)
		if err != nil {
			t.Fatal(err)
		}
		chunks := stream.Chunks()
		if len(chunks) != 3 {
			t.Fatalf("%s sealed chunks = %d, want 3", app, len(chunks))
		}
		if chunks[0].End.Before(chunks[1].Start) {
			t.Fatalf("%s chunks A/B do not overlap: A end=%s B start=%s",
				app, chunks[0].End, chunks[1].Start)
		}
		if chunks[1].End.Before(chunks[2].Start) {
			t.Fatalf("%s chunks B/C do not overlap: B end=%s C start=%s",
				app, chunks[1].End, chunks[2].Start)
		}
	}

	if engine.StreamCount() != 4 {
		t.Fatalf("stream count = %d, want 4", engine.StreamCount())
	}

	forward := mustCollectQuery(t, engine, logstream.QueryOptions{Direction: logstream.Forward})
	wantForward := sortTable(records, logstream.Forward, true)
	if len(forward) != len(wantForward) {
		t.Fatalf("forward merged count = %d, single-table unique count = %d",
			len(forward), len(wantForward))
	}
	assertEntrySequence(t, forward, wantForward)

	backward := mustCollectQuery(t, engine, logstream.QueryOptions{Direction: logstream.Backward})
	wantBackward := sortTable(records, logstream.Backward, true)
	assertEntrySequence(t, backward, wantBackward)

	limitedForward := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction: logstream.Forward,
		Limit:     25,
	})
	assertEntrySequence(t, limitedForward, wantForward[:25])

	limitedBackward := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction: logstream.Backward,
		Limit:     25,
	})
	assertEntrySequence(t, limitedBackward, wantBackward[:25])

	paged := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction: logstream.Forward,
		Offset:    100,
		Limit:     37,
	})
	assertEntrySequence(t, paged, wantForward[100:137])

	rangeStart := testBaseTime.Add(40 * time.Second)
	rangeEnd := testBaseTime.Add(80 * time.Second)
	ranged := mustCollectQuery(t, engine, logstream.QueryOptions{
		Direction: logstream.Forward,
		Start:     rangeStart,
		End:       rangeEnd,
	})
	wantRanged := sortTable(recordsInRange(records, rangeStart, rangeEnd), logstream.Forward, true)
	assertEntrySequence(t, ranged, wantRanged)

	alphaLabels := logstream.Labels{"app": "alpha", "env": "merge-consistency"}
	alphaFingerprint := alphaLabels.Fingerprint()
	var alphaRecords []tableRecord
	for _, record := range records {
		if record.fingerprint == alphaFingerprint {
			alphaRecords = append(alphaRecords, record)
		}
	}
	alphaForward := mustCollectQuery(t, engine, logstream.QueryOptions{
		Matchers:  []logstream.LabelMatcher{{Name: "app", Value: "alpha"}},
		Direction: logstream.Forward,
	})
	assertEntrySequence(t, alphaForward, sortTable(alphaRecords, logstream.Forward, true))

	alphaBackwardIterator, err := engine.QueryLabels(alphaLabels, logstream.QueryOptions{
		Direction: logstream.Backward,
	})
	if err != nil {
		t.Fatalf("QueryLabels backward failed: %v", err)
	}
	alphaBackward, err := logstream.Collect(alphaBackwardIterator)
	if err != nil {
		t.Fatalf("Collect alpha backward failed: %v", err)
	}
	assertEntrySequence(t, alphaBackward, sortTable(alphaRecords, logstream.Backward, true))

	betaGamma := mustCollectQuery(t, engine, logstream.QueryOptions{
		Selector: func(labels logstream.Labels) bool {
			return labels["app"] == "beta" || labels["app"] == "gamma"
		},
		Direction: logstream.Forward,
	})
	if len(betaGamma) != len(sortTable(
		filterRecordsByFingerprint(records,
			logstream.Labels{"app": "beta", "env": "merge-consistency"}.Fingerprint(),
			logstream.Labels{"app": "gamma", "env": "merge-consistency"}.Fingerprint()),
		logstream.Forward, true)) {
		t.Fatalf("selector merged count = %d", len(betaGamma))
	}
}

func filterRecordsByFingerprint(records []tableRecord, fingerprints ...uint64) []tableRecord {
	wanted := make(map[uint64]struct{}, len(fingerprints))
	for _, fingerprint := range fingerprints {
		wanted[fingerprint] = struct{}{}
	}
	filtered := make([]tableRecord, 0)
	for _, record := range records {
		if _, ok := wanted[record.fingerprint]; ok {
			filtered = append(filtered, record)
		}
	}
	return filtered
}
