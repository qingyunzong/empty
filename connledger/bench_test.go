package connledger

import (
	"fmt"
	"runtime"
	"testing"
)

func setMaxProcs(n int) int { return runtime.GOMAXPROCS(n) }

// BenchmarkMixedSingleCore drives a realistic acquire/release workload with
// GOMAXPROCS pinned to one core, measuring raw ledger throughput.
func BenchmarkMixedSingleCore(b *testing.B) {
	oldProcs := setMaxProcs(1)
	defer setMaxProcs(oldProcs)

	l := openTest(b, Config{Sync: SyncNever})
	b.Cleanup(func() { _ = l.Close() })

	const live = 256
	for i := 0; i < live; i++ {
		if err := l.Acquire("tenant", fmt.Sprintf("c%d", i)); err != nil {
			b.Fatal(err)
		}
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		conn := fmt.Sprintf("c%d", i%live)
		if i&1 == 0 {
			if err := l.Release("tenant", conn); err != nil {
				b.Fatal(err)
			}
			if err := l.Acquire("tenant", conn); err != nil {
				b.Fatal(err)
			}
		} else {
			if err := l.Acquire("tenant", conn+"-alt"); err == nil {
				_ = l.Release("tenant", conn+"-alt")
			}
		}
	}
}

// BenchmarkAcquireReleaseSingleCore alternates release then re-acquire of a
// fixed connection set, the hottest control-plane path on one core.
func BenchmarkAcquireReleaseSingleCore(b *testing.B) {
	oldProcs := setMaxProcs(1)
	defer setMaxProcs(oldProcs)

	l := openTest(b, Config{Sync: SyncNever})
	b.Cleanup(func() { _ = l.Close() })

	const live = 128
	for i := 0; i < live; i++ {
		_ = l.Acquire("t", fmt.Sprintf("c%d", i))
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		conn := fmt.Sprintf("c%d", i%live)
		if err := l.Release("t", conn); err != nil {
			b.Fatal(err)
		}
		if err := l.Acquire("t", conn); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkAcquireReleaseParallel measures multi-goroutine throughput across
// many tenants (different shards, near-zero contention).
func BenchmarkAcquireReleaseParallel(b *testing.B) {
	l := openTest(b, Config{Sync: SyncNever, Shards: 64})
	b.Cleanup(func() { _ = l.Close() })

	b.ReportAllocs()
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		var i int
		for pb.Next() {
			tenant := fmt.Sprintf("t%d", i%64)
			conn := fmt.Sprintf("c-%p-%d", &i, i)
			if err := l.Acquire(tenant, conn); err != nil {
				b.Fatal(err)
			}
			if err := l.Release(tenant, conn); err != nil {
				b.Fatal(err)
			}
			i++
		}
	})
}

// BenchmarkIntervalSyncSingleCore uses the default periodic-fsync durability
// mode on one core to show the realistic production throughput.
func BenchmarkIntervalSyncSingleCore(b *testing.B) {
	oldProcs := setMaxProcs(1)
	defer setMaxProcs(oldProcs)

	l := openTest(b, Config{Sync: SyncInterval, SyncIntervalMS: 10})
	b.Cleanup(func() { _ = l.Close() })

	const live = 128
	for i := 0; i < live; i++ {
		_ = l.Acquire("t", fmt.Sprintf("c%d", i))
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		conn := fmt.Sprintf("c%d", i%live)
		if err := l.Release("t", conn); err != nil {
			b.Fatal(err)
		}
		if err := l.Acquire("t", conn); err != nil {
			b.Fatal(err)
		}
	}
}
