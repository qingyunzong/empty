package progress

import (
	"sync/atomic"
	"testing"
)

func newBenchmarkStore(b *testing.B, opts ...Option) *Store {
	b.Helper()
	dir := b.TempDir()
	allOpts := append([]Option{WithSnapshotEvery(0)}, opts...)
	s, err := Open(dir, allOpts...)
	if err != nil {
		b.Fatalf("Open: %v", err)
	}
	b.Cleanup(func() { _ = s.Close() })
	return s
}

// BenchmarkReportAdjacent measures the representative shard-progress path:
// every report extends one continuously merged interval.
func BenchmarkReportAdjacent(b *testing.B) {
	s := newBenchmarkStore(b)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := s.Report(Range{Start: int64(i), End: int64(i + 1)}); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkReportRepeated measures idempotent overlapping reports, including
// WAL framing and CRC work.
func BenchmarkReportRepeated(b *testing.B) {
	s := newBenchmarkStore(b)
	r := Range{Start: 0, End: 1 << 40}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := s.Report(r); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkReportSparseUnique measures growing sorted interval state.
func BenchmarkReportSparseUnique(b *testing.B) {
	s := newBenchmarkStore(b)
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		start := int64(i) * 4096
		if err := s.Report(Range{Start: start, End: start + 1024}); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkReportConcurrentAdjacent exercises the serialized merge/WAL path
// from multiple goroutines.
func BenchmarkReportConcurrentAdjacent(b *testing.B) {
	s := newBenchmarkStore(b)
	var next atomic.Int64
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		for pb.Next() {
			i := next.Add(1)
			if err := s.Report(Range{Start: i, End: i + 1}); err != nil {
				b.Fatal(err)
			}
		}
	})
}
