package tsrange

import (
	"fmt"
	"math/rand"
	"os"
	"sort"
	"testing"
	"time"
)

const performanceRecordCount = 10_000_000
const performanceQueryWidth = 1000

func percentileDuration(durations []time.Duration, percentile float64) time.Duration {
	ordered := append([]time.Duration(nil), durations...)
	sort.Slice(ordered, func(i, j int) bool { return ordered[i] < ordered[j] })
	index := int(float64(len(ordered)-1) * percentile)
	return ordered[index]
}

// TestQueryLatencyDistributionExisting measures a reusable dataset created by
// TestPerformance10M with TSTRANGE_PERF_DIR. It is opt-in.
func TestQueryLatencyDistributionExisting(t *testing.T) {
	dir := os.Getenv("TSTRANGE_QUERY_DIR")
	if dir == "" {
		t.Skip("set TSTRANGE_QUERY_DIR to a 10,000,000-record data directory")
	}
	store, err := Open(Options{Dir: dir, CheckpointRecords: defaultCheckpointRecords})
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	defer func() { _ = store.Close() }()

	recordCount := int(store.Stats().Records)
	const queryCount = 10_000
	const warmupCount = 1_000
	rng := rand.New(rand.NewSource(0x4242))
	starts := make([]int64, queryCount)
	for index := range starts {
		starts[index] = rng.Int63n(int64(recordCount - performanceQueryWidth + 1))
	}

	for index := 0; index < warmupCount; index++ {
		records, err := store.QueryRange(starts[index%queryCount], starts[index%queryCount]+performanceQueryWidth)
		if err != nil || len(records) != performanceQueryWidth {
			t.Fatalf("warmup %d: records=%d err=%v", index, len(records), err)
		}
	}

	latencies := make([]time.Duration, queryCount)
	for index, start := range starts {
		started := time.Now()
		records, err := store.QueryRange(start, start+performanceQueryWidth)
		latencies[index] = time.Since(started)
		if err != nil || len(records) != performanceQueryWidth {
			t.Fatalf("query %d: records=%d err=%v", index, len(records), err)
		}
	}
	t.Logf("10k query latency: p50=%s p95=%s p99=%s p999=%s max=%s",
		percentileDuration(latencies, 0.50),
		percentileDuration(latencies, 0.95),
		percentileDuration(latencies, 0.99),
		percentileDuration(latencies, 0.999),
		percentileDuration(latencies, 1.0))
	if percentileDuration(latencies, 0.99) > 500*time.Microsecond {
		t.Fatalf("P99 exceeds 500us")
	}
}

// TestPerformance10M is an opt-in acceptance test. Run with:
// TSTRANGE_PERF_10M=1 go test -run TestPerformance10M -v -count=1 -timeout 30m .
func TestPerformance10M(t *testing.T) {
	if os.Getenv("TSTRANGE_PERF_10M") == "" {
		t.Skip("set TSTRANGE_PERF_10M=1 to build and measure a 10,000,000-record log")
	}

	dir := os.Getenv("TSTRANGE_PERF_DIR")
	if dir == "" {
		dir = t.TempDir()
	} else if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatalf("create perf dir: %v", err)
	}
	store, err := Open(Options{Dir: dir, CheckpointRecords: defaultCheckpointRecords})
	if err != nil {
		t.Fatalf("Open: %v", err)
	}

	appendStarted := time.Now()
	for index := 0; index < performanceRecordCount; index++ {
		record := Record{
			Timestamp: int64(index),
			EntityID:  fmt.Sprintf("entity-%04d", index%1000),
			Value:     float64(index) / 1000.0,
		}
		if _, err := store.Append(record); err != nil {
			t.Fatalf("Append %d: %v", index, err)
		}
		if index > 0 && index%1_000_000 == 0 {
			t.Logf("appended %d/%d in %s", index, performanceRecordCount, time.Since(appendStarted).Round(time.Millisecond))
		}
	}
	appendDuration := time.Since(appendStarted)
	stats := store.Stats()

	indexToPayloadRatio := float64(stats.IndexCapacityBytes) / float64(stats.PayloadBytes)
	indexToFileRatio := float64(stats.IndexCapacityBytes) / float64(stats.ValidBytes)
	t.Logf("append: %s (%.0f records/s)", appendDuration.Round(time.Millisecond), float64(performanceRecordCount)/appendDuration.Seconds())
	t.Logf("storage: file=%d bytes payload=%d bytes index_entries=%d index_capacity=%d bytes", stats.ValidBytes, stats.PayloadBytes, stats.IndexEntries, stats.IndexCapacityBytes)
	t.Logf("index overhead: %.4f%% of payload, %.4f%% of log file", indexToPayloadRatio*100, indexToFileRatio*100)
	if indexToPayloadRatio > 0.04 {
		t.Fatalf("index/payload overhead %.2f%% exceeds 4%%", indexToPayloadRatio*100)
	}

	rng := rand.New(rand.NewSource(0x5eed))
	const queryCount = 2000
	starts := make([]int64, queryCount)
	for index := range starts {
		starts[index] = rng.Int63n(performanceRecordCount - performanceQueryWidth + 1)
	}

	for index := 0; index < 200; index++ {
		start := starts[index%len(starts)]
		records, err := store.QueryRange(start, start+performanceQueryWidth)
		if err != nil {
			t.Fatalf("warmup query %d: %v", index, err)
		}
		if len(records) != performanceQueryWidth {
			t.Fatalf("warmup query at %d returned %d records", start, len(records))
		}
	}

	latencies := make([]time.Duration, queryCount)
	for index, start := range starts {
		started := time.Now()
		records, err := store.QueryRange(start, start+performanceQueryWidth)
		latencies[index] = time.Since(started)
		if err != nil {
			t.Fatalf("query %d at %d: %v", index, start, err)
		}
		if len(records) != performanceQueryWidth {
			t.Fatalf("query %d at %d returned %d records", index, start, len(records))
		}
	}

	p50 := percentileDuration(latencies, 0.50)
	p95 := percentileDuration(latencies, 0.95)
	p99 := percentileDuration(latencies, 0.99)
	maxLatency := percentileDuration(latencies, 1.0)
	t.Logf("warm query latency: p50=%s p95=%s p99=%s max=%s", p50, p95, p99, maxLatency)
	if p99 > 500*time.Microsecond {
		t.Fatalf("P99 query latency %s exceeds 500us", p99)
	}

	if err := store.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	reopenStarted := time.Now()
	reopened, err := Open(Options{Dir: dir, CheckpointRecords: defaultCheckpointRecords})
	reopenDuration := time.Since(reopenStarted)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	reopenedStats := reopened.Stats()
	t.Logf("recovery/rebuild index: %s; records=%d truncated=%d bytes", reopenDuration.Round(time.Millisecond), reopenedStats.Records, reopenedStats.Recovery.TruncatedBytes)
	if reopenedStats.Records != performanceRecordCount || reopenedStats.Recovery.TruncatedBytes != 0 {
		t.Fatalf("recovered stats = %+v", reopenedStats)
	}

	recoveryLatencies := make([]time.Duration, 500)
	for index := range recoveryLatencies {
		start := starts[index]
		started := time.Now()
		records, err := reopened.QueryRange(start, start+performanceQueryWidth)
		recoveryLatencies[index] = time.Since(started)
		if err != nil || len(records) != performanceQueryWidth {
			t.Fatalf("reopened query %d: records=%d err=%v", index, len(records), err)
		}
	}
	recoveryP99 := percentileDuration(recoveryLatencies, 0.99)
	t.Logf("post-recovery query latency: p50=%s p99=%s max=%s", percentileDuration(recoveryLatencies, 0.5), recoveryP99, percentileDuration(recoveryLatencies, 1))
	if recoveryP99 > 500*time.Microsecond {
		t.Fatalf("post-recovery P99 %s exceeds 500us", recoveryP99)
	}
	if err := reopened.Close(); err != nil {
		t.Fatalf("reopened Close: %v", err)
	}
}
