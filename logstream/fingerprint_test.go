package logstream_test

import (
	"errors"
	"strings"
	"testing"
	"time"

	"prescreen.local/ps-e725b52731/logstream"
)

func TestDeterministicLabelFingerprint(t *testing.T) {
	labelsA := logstream.Labels{
		"service": "ingester",
		"cluster": "prod-east",
		"zone":    "a",
		"empty":   "",
	}
	labelsB := logstream.Labels{
		"zone":    "a",
		"empty":   "",
		"cluster": "prod-east",
		"service": "ingester",
	}

	fingerprintA := labelsA.Fingerprint()
	fingerprintB := labelsB.Fingerprint()
	if fingerprintA != fingerprintB {
		t.Fatalf("map order changed fingerprint: %016x != %016x", fingerprintA, fingerprintB)
	}
	if fingerprintA == 0 {
		t.Fatal("fingerprint should be a non-zero 64-bit hash for non-empty canonical encoding")
	}

	changedValue := logstream.Labels{
		"service": "ingester",
		"cluster": "prod-east",
		"zone":    "b",
	}
	if fingerprintA == changedValue.Fingerprint() {
		t.Fatal("different label values produced the same fingerprint")
	}

	changedKey := logstream.Labels{
		"service": "ingester",
		"cluster": "prod-west",
		"zone":    "a",
	}
	if fingerprintA == changedKey.Fingerprint() {
		t.Fatal("different label sets produced the same fingerprint")
	}

	if logstream.FingerprintLabels(nil) != logstream.FingerprintLabels(map[string]string{}) {
		t.Fatal("nil and empty label maps should have the same canonical fingerprint")
	}

	// Repeated calculation must remain stable across calls.
	if logstream.FingerprintLabels(labelsA) != fingerprintA {
		t.Fatal("fingerprint calculation is not deterministic across calls")
	}
}

func TestChunkHeadCompressionStats(t *testing.T) {
	stream := logstream.NewStream(0x1234, logstream.Labels{"stream": "stats"}, logstream.Config{})
	lines := []string{
		strings.Repeat("alpha-log-line-", 50),
		strings.Repeat("beta-log-line-", 50),
		strings.Repeat("gamma-log-line-", 50),
	}

	var rawBytes int64
	for i, line := range lines {
		result, err := stream.Append(logstream.Entry{
			Timestamp: testBaseTime.Add(time.Duration(i) * time.Second),
			Line:      line,
		})
		if err != nil {
			t.Fatalf("Append failed: %v", err)
		}
		if result.Head.LineCount != i+1 {
			t.Fatalf("head line count = %d, want %d", result.Head.LineCount, i+1)
		}
		rawBytes += int64(len(line))
	}

	chunk, err := stream.Cut()
	if err != nil {
		t.Fatalf("Cut failed: %v", err)
	}
	if chunk.LineCount != len(lines) {
		t.Fatalf("chunk line count = %d, want %d", chunk.LineCount, len(lines))
	}
	if chunk.RawBytes != rawBytes {
		t.Fatalf("raw bytes = %d, want %d", chunk.RawBytes, rawBytes)
	}
	if chunk.CompressedBytes <= 0 {
		t.Fatal("compressed bytes should be positive")
	}
	if chunk.CompressedBytes >= chunk.RawBytes {
		t.Fatalf("repetitive payload should compress: compressed=%d raw=%d",
			chunk.CompressedBytes, chunk.RawBytes)
	}
	if !chunk.Start.Equal(testBaseTime) || !chunk.End.Equal(testBaseTime.Add(2*time.Second)) {
		t.Fatalf("chunk range = [%s, %s], want [%s, %s]",
			chunk.Start, chunk.End, testBaseTime, testBaseTime.Add(2*time.Second))
	}
	if chunk.Reason != logstream.CutManual {
		t.Fatalf("reason = %q, want %q", chunk.Reason, logstream.CutManual)
	}

	// The sealed chunk must be queryable through the engine store/codec path.
	engine := newTestEngine(t, logstream.Config{})
	labels := logstream.Labels{"stream": "stats"}
	if _, err := engine.Append(labels, logstream.Entry{
		Timestamp: testBaseTime,
		Line:      lines[0],
	}); err != nil {
		t.Fatalf("engine append failed: %v", err)
	}
	if _, err := engine.CutStream(labels); err != nil {
		t.Fatalf("CutStream failed: %v", err)
	}
	entries := mustCollectQuery(t, engine, logstream.QueryOptions{Direction: logstream.Forward})
	if len(entries) != 1 || entries[0].Line != lines[0] {
		t.Fatalf("sealed chunk query returned %+v", entries)
	}
}

func TestOutOfOrderWindowAndSealedWatermark(t *testing.T) {
	clock := testBaseTime
	config := deterministicConfig(&clock)
	config.MaxUnorderedWindow = 10 * time.Second
	engine := newTestEngine(t, config)
	labels := logstream.Labels{"app": "ooo"}

	mustAppend(t, engine, labels, testBaseTime.Add(100*time.Second), "newest-100")

	_, err := engine.Append(labels, logstream.Entry{
		Timestamp: testBaseTime.Add(80 * time.Second),
		Line:      "too-old-for-window",
	})
	if !errors.Is(err, logstream.ErrOutOfOrder) {
		t.Fatalf("expected ErrOutOfOrder, got %v", err)
	}

	// Five seconds of lag is inside the finite window and must be reordered.
	mustAppend(t, engine, labels, testBaseTime.Add(95*time.Second), "late-95")
	stream, err := engine.Stream(labels)
	if err != nil {
		t.Fatal(err)
	}
	head := stream.HeadEntries()
	if len(head) != 2 || !head[0].Timestamp.Equal(testBaseTime.Add(95*time.Second)) || head[0].Line != "late-95" {
		t.Fatalf("head was not chronologically reordered: %+v", head)
	}

	chunk, err := stream.Cut()
	if err != nil {
		t.Fatalf("Cut failed: %v", err)
	}
	if !chunk.Start.Equal(testBaseTime.Add(95 * time.Second)) {
		t.Fatalf("sealed watermark start = %s, want %s", chunk.Start, testBaseTime.Add(95*time.Second))
	}

	_, err = engine.Append(labels, logstream.Entry{
		Timestamp: testBaseTime.Add(94 * time.Second),
		Line:      "before-sealed-watermark",
	})
	if !errors.Is(err, logstream.ErrTooOld) {
		t.Fatalf("expected ErrTooOld, got %v", err)
	}

	// Timestamp equal to the minimum sealed watermark is inclusive and accepted.
	mustAppend(t, engine, labels, testBaseTime.Add(95*time.Second), "at-watermark")
}

func TestPerStreamRateAndTotalByteQuota(t *testing.T) {
	clock := testBaseTime
	rateConfig := logstream.Config{
		Now:                     func() time.Time { return clock },
		MaxUnorderedWindow:      time.Hour,
		MaxChunkCompressedBytes: 1 << 30,
		MaxChunkAge:             time.Hour,
		ChunkIdlePeriod:         time.Hour,
		MaxStreamBytesPerSecond: 10,
	}
	rateEngine := newTestEngine(t, rateConfig)
	rateLabels := logstream.Labels{"app": "rate"}

	mustAppend(t, rateEngine, rateLabels, testBaseTime, "12345") // 5 bytes, tokens 10 -> 5
	mustAppend(t, rateEngine, rateLabels, testBaseTime, "12345") // 5 bytes, tokens 5 -> 0
	_, err := rateEngine.Append(rateLabels, logstream.Entry{Timestamp: testBaseTime, Line: "x"})
	if !errors.Is(err, logstream.ErrRateLimited) {
		t.Fatalf("expected ErrRateLimited, got %v", err)
	}

	clock = clock.Add(time.Second)
	mustAppend(t, rateEngine, rateLabels, clock, strings.Repeat("y", 10)) // refill 10 tokens
	_, err = rateEngine.Append(rateLabels, logstream.Entry{Timestamp: clock, Line: "z"})
	if !errors.Is(err, logstream.ErrRateLimited) {
		t.Fatalf("expected second same-clock rejection, got %v", err)
	}

	quotaConfig := logstream.Config{MaxTotalBytes: 10}
	quotaEngine := newTestEngine(t, quotaConfig)
	quotaLabels := logstream.Labels{"app": "quota"}
	mustAppend(t, quotaEngine, quotaLabels, testBaseTime, strings.Repeat("a", 6))

	_, err = quotaEngine.Append(quotaLabels, logstream.Entry{
		Timestamp: testBaseTime,
		Line:      strings.Repeat("b", 5),
	})
	if !errors.Is(err, logstream.ErrQuotaExceeded) {
		t.Fatalf("expected ErrQuotaExceeded, got %v", err)
	}

	usedBytes, usedLines := quotaEngine.Usage()
	if usedBytes != 6 || usedLines != 1 {
		t.Fatalf("usage = (%d bytes, %d lines), want (6, 1)", usedBytes, usedLines)
	}

	mustAppend(t, quotaEngine, quotaLabels, testBaseTime, strings.Repeat("c", 4))
	usedBytes, usedLines = quotaEngine.Usage()
	if usedBytes != 10 || usedLines != 2 {
		t.Fatalf("usage after accepted fill = (%d bytes, %d lines), want (10, 2)", usedBytes, usedLines)
	}
}
