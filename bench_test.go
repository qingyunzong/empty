package compilecache_test

import (
	"fmt"
	"strconv"
	"sync/atomic"
	"testing"

	"prescreen.local/ps-c34cca0193"
)

const benchmarkKeyCount = 4096

var benchmarkIndex = []byte("compiled-artifact-index")
var benchmarkDependencies = []compilecache.Key{"header-0001.h", "header-0002.h"}

func newBenchmarkCache(b *testing.B) *compilecache.Cache {
	b.Helper()
	cache, err := compilecache.Open(b.TempDir(), compilecache.WithSnapshotThreshold(0))
	if err != nil {
		b.Fatalf("Open: %v", err)
	}
	b.Cleanup(func() { _ = cache.Close() })

	keys := make([]compilecache.Key, benchmarkKeyCount)
	for i := range keys {
		keys[i] = compilecache.Key(fmt.Sprintf("source-%04d", i))
		entry := compilecache.Entry{
			Key:          keys[i],
			Index:        compilecache.Index{Data: benchmarkIndex},
			Dependencies: benchmarkDependencies,
		}
		if err := cache.PutEntry(entry); err != nil {
			b.Fatalf("seed %d: %v", i, err)
		}
	}
	return cache
}

func BenchmarkGetSequential(b *testing.B) {
	cache := newBenchmarkCache(b)
	keys := make([]compilecache.Key, benchmarkKeyCount)
	for i := range keys {
		keys[i] = compilecache.Key(fmt.Sprintf("source-%04d", i))
	}

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		key := keys[i&(benchmarkKeyCount-1)]
		entry, ok := cache.GetEntry(key)
		if !ok || entry.Key != key {
			b.Fatalf("missing %s", key)
		}
	}
}

func BenchmarkGetParallel(b *testing.B) {
	cache := newBenchmarkCache(b)
	keys := make([]compilecache.Key, benchmarkKeyCount)
	for i := range keys {
		keys[i] = compilecache.Key(fmt.Sprintf("source-%04d", i))
	}

	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		index := 0
		for pb.Next() {
			key := keys[index&(benchmarkKeyCount-1)]
			index++
			if _, ok := cache.GetEntry(key); !ok {
				b.Fatalf("missing %s", key)
			}
		}
	})
}

func BenchmarkPutSequential(b *testing.B) {
	cache, err := compilecache.Open(b.TempDir(),
		compilecache.WithSnapshotThreshold(0),
		compilecache.WithInitialCapacity(1<<20),
	)
	if err != nil {
		b.Fatalf("Open: %v", err)
	}
	b.Cleanup(func() { _ = cache.Close() })
	var keyBuffer [32]byte

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		encoded := strconv.AppendInt(keyBuffer[:0], int64(i), 10)
		key := compilecache.Key(encoded)
		if err := cache.Put(key, benchmarkIndex, benchmarkDependencies...); err != nil {
			b.Fatalf("Put %d: %v", i, err)
		}
	}
}

func BenchmarkPutUpsertSequential(b *testing.B) {
	cache := newBenchmarkCache(b)
	keys := make([]compilecache.Key, benchmarkKeyCount)
	for i := range keys {
		keys[i] = compilecache.Key(fmt.Sprintf("source-%04d", i))
	}

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		key := keys[i&(benchmarkKeyCount-1)]
		if err := cache.Put(key, benchmarkIndex, benchmarkDependencies...); err != nil {
			b.Fatalf("Put %s: %v", key, err)
		}
	}
}

func BenchmarkPutParallel(b *testing.B) {
	cache := newBenchmarkCache(b)

	b.ResetTimer()
	var counter int64
	b.RunParallel(func(pb *testing.PB) {
		var keyBuffer [32]byte
		for pb.Next() {
			index := atomic.AddInt64(&counter, 1)
			encoded := strconv.AppendInt(keyBuffer[:0], index, 10)
			key := compilecache.Key(encoded)
			if err := cache.Put(key, benchmarkIndex, benchmarkDependencies...); err != nil {
				b.Fatalf("Put: %v", err)
			}
		}
	})
}

func BenchmarkInvalidateMutation(b *testing.B) {
	cache := newBenchmarkCache(b)
	roots := make([]compilecache.Key, 1024)
	for i := range roots {
		roots[i] = compilecache.Key(fmt.Sprintf("cascade-root-%04d", i))
		if err := cache.Put(roots[i], benchmarkIndex, compilecache.Key(fmt.Sprintf("edge-%04d", i))); err != nil {
			b.Fatal(err)
		}
	}

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		root := roots[i&(len(roots)-1)]
		if _, err := cache.Invalidate(root); err != nil {
			b.Fatal(err)
		}
	}
}
