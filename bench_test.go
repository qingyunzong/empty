package taskstate

import (
	"fmt"
	"path/filepath"
	"runtime"
	"strconv"
	"testing"
	"time"
)

func benchmarkStore(b *testing.B, pool int) *Store {
	b.Helper()
	path := filepath.Join(b.TempDir(), "bench.wal")
	st, err := Open(path,
		WithDurability(DurabilityNone),
		WithMaxBatchBytes(8<<20),
	)
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = st.Close() })
	for i := 0; i < pool; i++ {
		if err := st.Create(fmt.Sprintf("task-%08d", i), nil); err != nil {
			b.Fatal(err)
		}
	}
	b.ResetTimer()
	return st
}

// BenchmarkClaimReleaseSingleCore measures the in-memory state-machine path
// with one OS thread. The WAL is still appended, but acknowledgements are not
// waiting for fsync (DurabilityNone).
func BenchmarkClaimReleaseSingleCore(b *testing.B) {
	old := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(old)

	st := benchmarkStore(b, 8192)
	for i := 0; i < b.N; i++ {
		lease, err := st.Claim("bench", time.Minute)
		if err != nil {
			b.Fatal(err)
		}
		if err := st.Release(lease); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	ops := float64(b.N) * 2
	b.ReportMetric(ops/b.Elapsed().Seconds(), "ops/s")
}

// BenchmarkClaimReleaseParallel exercises the same path with concurrent
// claim/release traffic while still running on one OS thread.
func BenchmarkClaimReleaseParallel(b *testing.B) {
	old := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(old)

	st := benchmarkStore(b, 65536)
	b.SetParallelism(32)
	b.RunParallel(func(pb *testing.PB) {
		for pb.Next() {
			lease, err := st.Claim("bench", time.Minute)
			if err != nil {
				b.Fatal(err)
			}
			if err := st.Release(lease); err != nil {
				b.Fatal(err)
			}
		}
	})
	b.StopTimer()
	ops := float64(b.N) * 2
	b.ReportMetric(ops/b.Elapsed().Seconds(), "ops/s")
}

// BenchmarkLifecycleSingleCore includes Create, Claim and Commit for every
// iteration and reports all three operations in ops/s.
func BenchmarkLifecycleSingleCore(b *testing.B) {
	old := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(old)

	path := filepath.Join(b.TempDir(), "lifecycle-bench.wal")
	st, err := Open(path,
		WithDurability(DurabilityNone),
		WithMaxBatchBytes(8<<20),
	)
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = st.Close() })
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		id := strconv.Itoa(i)
		if err := st.Create(id, nil); err != nil {
			b.Fatal(err)
		}
		lease, err := st.Claim("bench", time.Minute)
		if err != nil {
			b.Fatal(err)
		}
		if err := st.Commit(lease, nil); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	ops := float64(b.N) * 3
	b.ReportMetric(ops/b.Elapsed().Seconds(), "ops/s")
}

// BenchmarkClaimReleaseStrictParallel measures acknowledged, fdatasync-backed
// operations. Throughput is storage-bound; concurrent callers amortize one
// flush over a group of records.
func BenchmarkClaimReleaseStrictParallel(b *testing.B) {
	old := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(old)

	path := filepath.Join(b.TempDir(), "strict-bench.wal")
	st, err := Open(path, WithDurability(DurabilityStrict), WithMaxBatchBytes(8<<20))
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = st.Close() })
	for i := 0; i < 2048; i++ {
		if err := st.Create(fmt.Sprintf("strict-%08d", i), nil); err != nil {
			b.Fatal(err)
		}
	}
	b.ResetTimer()
	b.SetParallelism(64)
	b.RunParallel(func(pb *testing.PB) {
		for pb.Next() {
			lease, err := st.Claim("bench", time.Minute)
			if err != nil {
				b.Fatal(err)
			}
			if err := st.Release(lease); err != nil {
				b.Fatal(err)
			}
		}
	})
	b.StopTimer()
	ops := float64(b.N) * 2
	b.ReportMetric(ops/b.Elapsed().Seconds(), "ops/s")
}
