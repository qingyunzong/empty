package mvccwatermark

import (
	"bytes"
	"fmt"
	"math/rand"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

type oracleRecord struct {
	seq     Seq
	key     string
	value   []byte
	deleted bool
}

type commitOracle struct {
	mu      sync.RWMutex
	records map[string][]oracleRecord
}

func newCommitOracle() *commitOracle {
	return &commitOracle{records: make(map[string][]oracleRecord)}
}

func (o *commitOracle) record(version Version) {
	o.mu.Lock()
	defer o.mu.Unlock()
	o.records[version.Key] = append(o.records[version.Key], oracleRecord{
		seq:     version.Seq,
		key:     version.Key,
		value:   append([]byte(nil), version.Value...),
		deleted: version.Deleted,
	})
}

func (o *commitOracle) expected(key string, at Seq) ([]byte, bool, bool) {
	o.mu.RLock()
	defer o.mu.RUnlock()

	var latest *oracleRecord
	for i := range o.records[key] {
		record := &o.records[key][i]
		if record.seq <= at && (latest == nil || record.seq > latest.seq) {
			latest = record
		}
	}
	if latest == nil {
		return nil, false, false
	}
	return append([]byte(nil), latest.value...), latest.deleted, true
}

func TestHighConcurrencyLongShortTransactionsWithRace(t *testing.T) {
	duration := 1200 * time.Millisecond
	if raw := os.Getenv("MVCC_STRESS_DURATION"); raw != "" {
		parsed, err := time.ParseDuration(raw)
		if err != nil {
			t.Fatalf("invalid MVCC_STRESS_DURATION: %v", err)
		}
		duration = parsed
	}

	landmarkStore, err := NewLandmarkStore(filepath.Join(t.TempDir(), "stress.landmark"))
	if err != nil {
		t.Fatal(err)
	}
	registry := NewRegistry()
	store := NewLayeredStore(registry, WithLandmark(landmarkStore))
	oracle := newCommitOracle()
	store.OnCommit = oracle.record

	const keyCount = 16
	keys := make([]string, keyCount)
	for i := range keys {
		keys[i] = fmt.Sprintf("key-%02d", i)
		for generation := 0; generation < 4; generation++ {
			payload := []byte(fmt.Sprintf("gen-%d-%s", generation, keys[i]))
			if _, err := store.Put(keys[i], payload); err != nil {
				t.Fatal(err)
			}
		}
	}

	longOne := store.BeginRead()
	longTwo := store.BeginRead()

	var writerOps atomic.Int64
	var readerOps atomic.Int64
	var gcCycles atomic.Int64
	var removedVersions atomic.Int64
	var mismatches atomic.Int64

	stop := make(chan struct{})
	var workload sync.WaitGroup

	for workerID := 0; workerID < 6; workerID++ {
		workload.Add(1)
		go func(id int) {
			defer workload.Done()
			rng := rand.New(rand.NewSource(int64(id*1000 + 1)))
			for {
				select {
				case <-stop:
					return
				default:
				}
				key := keys[rng.Intn(keyCount)]
				if rng.Intn(4) == 0 {
					if _, err := store.Delete(key); err != nil {
						t.Errorf("writer %d delete %s: %v", id, key, err)
						return
					}
				} else {
					payload := []byte(fmt.Sprintf("w%d-%d-%d", id, writerOps.Load(), rng.Int63()))
					if _, err := store.Put(key, payload); err != nil {
						t.Errorf("writer %d put %s: %v", id, key, err)
						return
					}
				}
				writerOps.Add(1)
			}
		}(workerID)
	}

	for readerID := 0; readerID < 12; readerID++ {
		workload.Add(1)
		go func(id int) {
			defer workload.Done()
			rng := rand.New(rand.NewSource(int64(readerID*1000 + 7)))
			for {
				select {
				case <-stop:
					return
				default:
				}
				snapshot := store.BeginRead()
				key := keys[rng.Intn(keyCount)]
				got, exists, err := store.Get(key, snapshot)
				if err != nil {
					t.Errorf("reader %d get %s: %v", id, key, err)
					snapshot.Release()
					return
				}

				want, deleted, known := oracle.expected(key, snapshot.Seq())
				if !known {
					t.Errorf("reader %d: oracle missing %s at seq %d", id, key, snapshot.Seq())
					mismatches.Add(1)
				} else if deleted {
					if exists || got != nil {
						t.Errorf("reader %d snapshot %d key %s: expected tombstone, got %q exists=%v",
							id, snapshot.Seq(), key, got, exists)
						mismatches.Add(1)
					}
				} else if !exists || !bytes.Equal(got, want) {
					t.Errorf("reader %d snapshot %d key %s: got %q exists=%v, want %q deleted=%v",
						id, snapshot.Seq(), key, got, exists, want, deleted)
					mismatches.Add(1)
				}
				snapshot.Release()
				readerOps.Add(1)
			}
		}(readerID)
	}

	var gcWorkers sync.WaitGroup
	gcWorkers.Add(1)
	go func() {
		defer gcWorkers.Done()
		ticker := time.NewTicker(5 * time.Millisecond)
		defer ticker.Stop()
		for {
			select {
			case <-stop:
				return
			case <-ticker.C:
				report, err := store.GCOnce()
				if err != nil {
					t.Errorf("GC: %v", err)
					return
				}
				gcCycles.Add(1)
				removedVersions.Add(int64(report.RemovedVersions))
			}
		}
	}()

	time.Sleep(duration)
	close(stop)
	workload.Wait()
	gcWorkers.Wait()

	if mismatches.Load() != 0 {
		t.Fatalf("MVCC read oracle mismatches: %d", mismatches.Load())
	}

	// The first three generations per key have immediate successors below the
	// long-view watermark. Concurrent GC must reclaim them while preserving the
	// fourth generation visible to the long snapshots.
	if concurrentRemoved := removedVersions.Load(); concurrentRemoved < keyCount*3 {
		t.Fatalf("concurrent GC removed %d versions while long views active, want >= %d",
			concurrentRemoved, keyCount*3)
	}

	for _, longView := range []*Snapshot{longOne, longTwo} {
		for _, key := range keys {
			got, exists, err := store.Get(key, longView)
			if err != nil {
				t.Fatalf("long view get %s: %v", key, err)
			}
			want, deleted, known := oracle.expected(key, longView.Seq())
			if !known {
				t.Fatalf("oracle missing long snapshot %s at %d", key, longView.Seq())
			}
			if deleted || !exists || !bytes.Equal(got, want) {
				t.Fatalf("long view seq %d key %s got=%q exists=%v deleted=%v want=%q",
					longView.Seq(), key, got, exists, deleted, want)
			}
		}
		longView.Release()
	}

	if active := registry.ActiveCount(); active != 0 {
		t.Fatalf("active snapshots after shutdown = %d, want 0", active)
	}

	var finalReport GCReport
	var finalRemoved int64
	for i := 0; i < 5; i++ {
		finalReport, err = store.GCOnce()
		if err != nil {
			t.Fatalf("final GC %d: %v", i, err)
		}
		finalRemoved += int64(finalReport.RemovedVersions)
	}

	if remaining := store.VersionCount(); remaining > keyCount {
		t.Fatalf("versions after convergence = %d, want at most %d current records", remaining, keyCount)
	}
	totalRemoved := removedVersions.Load() + finalRemoved
	if totalRemoved == 0 {
		t.Fatal("GC did not remove any historical versions")
	}

	finalView := store.BeginRead()
	defer finalView.Release()
	for _, key := range keys {
		got, exists, err := store.Get(key, finalView)
		if err != nil {
			t.Fatalf("post-convergence get %s: %v", key, err)
		}
		want, deleted, known := oracle.expected(key, finalView.Seq())
		if !known {
			t.Fatalf("oracle missing final snapshot %s", key)
		}
		if deleted {
			if exists || got != nil {
				t.Fatalf("final key %s resurrected: %q exists=%v", key, got, exists)
			}
		} else if !exists || !bytes.Equal(got, want) {
			t.Fatalf("final key %s mismatch: got %q exists=%v want %q", key, got, exists, want)
		}
	}

	loaded, err := landmarkStore.Load()
	if err != nil {
		t.Fatalf("load stress landmark: %v", err)
	}
	if loaded.Stage != StageCommitted || loaded.Epoch == 0 {
		t.Fatalf("invalid stress landmark: %+v", loaded)
	}

	t.Logf("ops writers=%d readers=%d gc_cycles=%d removed=%d final_versions=%d landmark_epoch=%d",
		writerOps.Load(), readerOps.Load(), gcCycles.Load(),
		totalRemoved,
		store.VersionCount(), loaded.Epoch)
}
