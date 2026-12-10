package pagecache

import (
	"context"
	"runtime"
	"testing"
)

// BenchmarkCacheHitSingleCore measures cache-hit throughput with the process
// constrained to one logical CPU, matching the single-core hit-rate target.
// Run with: go test -run=^$ -bench=BenchmarkCacheHitSingleCore -benchmem
func BenchmarkCacheHitSingleCore(b *testing.B) {
	old := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(old)

	c, err := Open(b.TempDir(), Options{Capacity: 4096, ShardCount: 64})
	if err != nil {
		b.Fatal(err)
	}
	defer c.Close()

	const ids = 1024
	pinned := make([]*Page, ids)
	for i := range pinned {
		p, err := c.Get(context.Background(), uint64(i))
		if err != nil {
			b.Fatal(err)
		}
		pinned[i] = p
	}
	b.ReportAllocs()
	b.ResetTimer()

	b.RunParallel(func(pb *testing.PB) {
		var i int
		for pb.Next() {
			id := uint64(i & (ids - 1))
			p, err := c.Get(context.Background(), id)
			if err != nil {
				b.Fatal(err)
			}
			if p.ID() != id {
				b.Fatalf("wrong page: got %d want %d", p.ID(), id)
			}
			p.Unpin()
			i++
		}
	})

	b.StopTimer()
	for _, p := range pinned {
		p.Unpin()
	}
}

// BenchmarkCacheHitMultiCore shows scaling when more CPUs are available.
func BenchmarkCacheHitMultiCore(b *testing.B) {
	c, err := Open(b.TempDir(), Options{Capacity: 4096, ShardCount: 64})
	if err != nil {
		b.Fatal(err)
	}
	defer c.Close()

	const ids = 1024
	pinned := make([]*Page, ids)
	for i := range pinned {
		p, err := c.Get(context.Background(), uint64(i))
		if err != nil {
			b.Fatal(err)
		}
		pinned[i] = p
	}
	b.ReportAllocs()
	b.ResetTimer()

	b.RunParallel(func(pb *testing.PB) {
		var i int
		for pb.Next() {
			id := uint64(i & (ids - 1))
			p, err := c.Get(context.Background(), id)
			if err != nil {
				b.Fatal(err)
			}
			p.Unpin()
			i++
		}
	})

	b.StopTimer()
	for _, p := range pinned {
		p.Unpin()
	}
}
