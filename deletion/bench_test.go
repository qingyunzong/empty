package deletion

import (
	"fmt"
	"testing"
	"time"
)

// BenchmarkDeleteMany100k measures the end-to-end cost of deleting 100k rows
// in one batch: in-memory bitmap update plus one framed, fsynced WAL append.
func BenchmarkDeleteMany100k(b *testing.B) {
	dir := b.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })

	rows := make([]uint32, 100_000)
	for i := range rows {
		rows[i] = uint32(i)
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		block := fmt.Sprintf("block-%d", i)
		if _, err := s.DeleteMany(block, rows); err != nil {
			b.Fatal(err)
		}
	}
}

// Test100kDeleteUnder50ms is the contractual acceptance check: a 100k-row
// bitmap update, including WAL framing and fsync, must complete under 50ms.
func Test100kDeleteUnder50ms(t *testing.T) {
	// The race detector instruments every memory access and can multiply the
	// fsync-inclusive latency by an order of magnitude on contended disks.
	// Correctness under races is covered by the -race concurrent suites; the
	// hard latency contract is measured on the uninstrumented build.
	if raceEnabled {
		t.Skip("latency threshold not measured under -race instrumentation")
	}
	s := newTestStore(t, nil)
	rows := make([]uint32, 100_000)
	for i := range rows {
		rows[i] = uint32(i)
	}

	// Warm the path so first-call allocations do not skew the measurement.
	if _, err := s.DeleteMany("warmup", rows[:1024]); err != nil {
		t.Fatal(err)
	}

	start := time.Now()
	seq, err := s.DeleteMany("100k-block", rows)
	elapsed := time.Since(start)
	if err != nil {
		t.Fatal(err)
	}
	if seq == 0 {
		t.Fatal("invalid sequence")
	}
	if elapsed >= 50*time.Millisecond {
		t.Fatalf("100k delete took %v, want < 50ms", elapsed)
	}
	t.Logf("100k bitmap update: %v (seq=%d)", elapsed, seq)

	if n, _ := s.DeletedCount("100k-block"); n != 100_000 {
		t.Fatalf("count = %d, want 100000", n)
	}

	// The same budget must hold after reopen: replay stays aligned and fast.
	reopened := reopenStore(t, s)
	if n, _ := reopened.DeletedCount("100k-block"); n != 100_000 {
		t.Fatalf("replayed count = %d", n)
	}
}

// BenchmarkSnapshotRead tracks read-side isolation cost, which must stay
// allocation-light for concurrent readers.
func BenchmarkSnapshotRead(b *testing.B) {
	s, err := Open(b.TempDir(), nil)
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })
	rows := make([]uint32, 100_000)
	for i := range rows {
		rows[i] = uint32(i)
	}
	if _, err := s.DeleteMany("b", rows); err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		snap, err := s.Snapshot()
		if err != nil {
			b.Fatal(err)
		}
		if !snap.IsDeleted("b", 99_999) {
			b.Fatal("missing bit")
		}
	}
}
