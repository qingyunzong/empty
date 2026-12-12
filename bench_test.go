package tsrange

import (
	"math/rand"
	"os"
	"runtime"
	"testing"
)

// BenchmarkQueryRange1000Existing measures against a dataset created by
// TestPerformance10M with TSTRANGE_PERF_DIR set.
func BenchmarkQueryRange1000Existing(b *testing.B) {
	dir := os.Getenv("TSTRANGE_BENCH_DIR")
	if dir == "" {
		b.Skip("set TSTRANGE_BENCH_DIR to a 10,000,000-record data directory")
	}

	store, err := Open(Options{Dir: dir, CheckpointRecords: defaultCheckpointRecords})
	if err != nil {
		b.Fatalf("Open: %v", err)
	}
	defer func() { _ = store.Close() }()

	recordCount := store.Stats().Records
	if recordCount < performanceQueryWidth {
		b.Fatalf("dataset has %d records", recordCount)
	}

	rng := rand.New(rand.NewSource(0xb00c))
	const startCount = 4096
	starts := make([]int64, startCount)
	for index := range starts {
		starts[index] = rng.Int63n(int64(recordCount - performanceQueryWidth + 1))
	}

	var sink []Record
	b.ReportAllocs()
	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		start := starts[iteration%startCount]
		records, err := store.QueryRange(start, start+performanceQueryWidth)
		if err != nil {
			b.Fatalf("QueryRange: %v", err)
		}
		if len(records) != performanceQueryWidth {
			b.Fatalf("returned %d records", len(records))
		}
		sink = records
	}
	runtime.KeepAlive(sink)
}

func BenchmarkAppendFrameEncoding(b *testing.B) {
	record := sampleRecord(42)
	payloadLength := recordEncodedSize(record)
	frame := make([]byte, frameLength(payloadLength))
	b.ReportAllocs()
	b.ResetTimer()
	for index := 0; index < b.N; index++ {
		if err := encodeFrame(frame, uint64(index+1), record); err != nil {
			b.Fatal(err)
		}
	}
}
