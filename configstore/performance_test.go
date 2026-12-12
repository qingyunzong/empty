package configstore

import (
	"fmt"
	"math/rand"
	"sort"
	"sync"
	"testing"
	"time"
)

const (
	perfSubtreeCount   = 64
	perfKeysPerSubtree = 64
	perfValueSize      = 128
	perfWorkers        = 16
	perfIterations     = 500
	perfP99Limit       = time.Millisecond
)

func seedPerformanceTree(tb testing.TB, store *Store) {
	tb.Helper()
	value := make([]byte, perfValueSize)
	for i := range value {
		value[i] = 'v'
	}
	for subtree := 0; subtree < perfSubtreeCount; subtree++ {
		changes := make([]Change, 0, perfKeysPerSubtree)
		for key := 0; key < perfKeysPerSubtree; key++ {
			path := fmt.Sprintf("/tree/%02d/key-%04d", subtree, key)
			changes = append(changes, Set(path, value))
		}
		if _, err := store.Commit(changes); err != nil {
			tb.Fatalf("seed subtree %d: %v", subtree, err)
		}
	}
}

func percentileDuration(sorted []time.Duration, percentile float64) time.Duration {
	if len(sorted) == 0 {
		return 0
	}
	index := int(float64(len(sorted))*percentile+0.999999) - 1
	if index < 0 {
		index = 0
	}
	if index >= len(sorted) {
		index = len(sorted) - 1
	}
	return sorted[index]
}

// TestMixedWorkloadSubtreeP99 runs 16 goroutines mixing point reads, subtree
// reads, historical version reads, single-subtree writes, and cross-subtree
// batches. It enforces the acceptance target for subtree query P99.
func TestMixedWorkloadSubtreeP99(t *testing.T) {
	if testing.Short() {
		t.Skip("P99 mixed workload is disabled in -short mode")
	}

	store := newTestStore(t, WithRetentionPolicy(RetentionPolicy{KeepLast: 4096}))
	seedPerformanceTree(t, store)

	start := make(chan struct{})
	var runWG sync.WaitGroup
	errorCh := make(chan error, perfWorkers)
	latencyByWorker := make([][]time.Duration, perfWorkers)

	for worker := 0; worker < perfWorkers; worker++ {
		runWG.Add(1)
		go func(worker int) {
			defer runWG.Done()
			<-start

			rng := rand.New(rand.NewSource(int64(worker+1) * 2654435761))
			latencies := make([]time.Duration, 0, perfIterations/5)
			workerPrefix := fmt.Sprintf("/worker-%02d", worker)

			for iteration := 0; iteration < perfIterations; iteration++ {
				operation := rng.Intn(100)
				subtree := rng.Intn(perfSubtreeCount)
				key := rng.Intn(perfKeysPerSubtree)
				seedPath := fmt.Sprintf("/tree/%02d/key-%04d", subtree, key)

				switch {
				case operation < 55:
					if _, _, err := store.Get(seedPath); err != nil {
						errorCh <- err
						return
					}
				case operation < 75:
					subtreePath := fmt.Sprintf("/tree/%02d", subtree)
					begin := time.Now()
					node, err := store.Subtree(subtreePath)
					latency := time.Since(begin)
					if err != nil {
						errorCh <- err
						return
					}
					if node == nil {
						errorCh <- fmt.Errorf("subtree %s returned nil node", subtreePath)
						return
					}
					latencies = append(latencies, latency)
				case operation < 85:
					version := uint64(rng.Intn(perfSubtreeCount) + 1)
					if _, _, err := store.GetVersion(version, seedPath); err != nil {
						errorCh <- err
						return
					}
				case operation < 95:
					value := []byte(fmt.Sprintf("%02d-%04d", worker, iteration))
					path := fmt.Sprintf("%s/key-%02d", workerPrefix, iteration%16)
					if _, err := store.Commit([]Change{Set(path, value)}); err != nil {
						errorCh <- err
						return
					}
				default:
					value := []byte(fmt.Sprintf("batch-%02d-%04d", worker, iteration))
					changes := []Change{
						Set(seedPath, value),
						Set(fmt.Sprintf("%s/batch-a", workerPrefix), value),
						Set(fmt.Sprintf("/cross/%02d/%04d", subtree, iteration), value),
					}
					if _, err := store.Commit(changes); err != nil {
						errorCh <- err
						return
					}
				}
			}
			latencyByWorker[worker] = latencies
		}(worker)
	}

	close(start)
	runWG.Wait()
	close(errorCh)
	for err := range errorCh {
		if err != nil {
			t.Fatal(err)
		}
	}

	var latencies []time.Duration
	for _, workerLatencies := range latencyByWorker {
		latencies = append(latencies, workerLatencies...)
	}
	sort.Slice(latencies, func(i, j int) bool { return latencies[i] < latencies[j] })
	p50 := percentileDuration(latencies, 0.50)
	p99 := percentileDuration(latencies, 0.99)
	maxLatency := latencies[len(latencies)-1]
	t.Logf("subtree queries=%d P50=%s P99=%s max=%s currentVersion=%d",
		len(latencies), p50, p99, maxLatency, store.Current().Version())

	if p99 > perfP99Limit {
		t.Fatalf("subtree query P99 = %s, limit %s", p99, perfP99Limit)
	}
}

func BenchmarkSubtreeQuery(b *testing.B) {
	store := newTestStore(b, WithRetentionPolicy(RetentionPolicy{KeepLast: 4096}))
	seedPerformanceTree(b, store)

	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		rng := rand.New(rand.NewSource(1))
		for pb.Next() {
			subtree := rng.Intn(perfSubtreeCount)
			path := fmt.Sprintf("/tree/%02d", subtree)
			if _, err := store.Subtree(path); err != nil {
				b.Fatal(err)
			}
		}
	})
}

func BenchmarkPointGet(b *testing.B) {
	store := newTestStore(b, WithRetentionPolicy(RetentionPolicy{KeepLast: 4096}))
	seedPerformanceTree(b, store)

	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		rng := rand.New(rand.NewSource(2))
		for pb.Next() {
			subtree := rng.Intn(perfSubtreeCount)
			key := rng.Intn(perfKeysPerSubtree)
			path := fmt.Sprintf("/tree/%02d/key-%04d", subtree, key)
			if _, _, err := store.Get(path); err != nil {
				b.Fatal(err)
			}
		}
	})
}

func BenchmarkMixed16SubtreeP99(b *testing.B) {
	store := newTestStore(b, WithRetentionPolicy(RetentionPolicy{KeepLast: 4096}))
	seedPerformanceTree(b, store)

	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		const workers = 16
		var wg sync.WaitGroup
		for worker := 0; worker < workers; worker++ {
			wg.Add(1)
			go func(worker int) {
				defer wg.Done()
				rng := rand.New(rand.NewSource(int64(worker) + int64(i)))
				for iteration := 0; iteration < 100; iteration++ {
					path := fmt.Sprintf("/tree/%02d", rng.Intn(perfSubtreeCount))
					if _, err := store.Subtree(path); err != nil {
						b.Error(err)
						return
					}
					if iteration%10 == 0 {
						_, _ = store.Commit([]Change{Set(
							fmt.Sprintf("/bench-worker/%d/%d", worker, iteration),
							[]byte("value"),
						)})
					}
				}
			}(worker)
		}
		wg.Wait()
	}
}
