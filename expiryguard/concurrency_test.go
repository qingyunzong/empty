package expiryguard

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"os"
	"strconv"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

type stressConfig struct {
	keys           int
	writers        int
	rounds         int
	readers        int
	cleaners       int
	segmentRecords int
}

func loadStressConfig() stressConfig {
	cfg := stressConfig{
		keys:           64,
		writers:        8,
		rounds:         8,
		readers:        12,
		cleaners:       3,
		segmentRecords: 64,
	}
	if raw := os.Getenv("GUARD_STRESS_SCALE"); raw != "" {
		scale, err := strconv.Atoi(raw)
		if err == nil && scale > 0 {
			cfg.keys *= scale
			cfg.rounds *= scale
			cfg.segmentRecords *= scale
		}
	}
	return cfg
}

func TestConcurrentExpiryConflictZeroResurrection(t *testing.T) {
	cfg := loadStressConfig()
	dir := t.TempDir()
	engine, err := Open(Options{
		Dir:               dir,
		MaxSegmentRecords: cfg.segmentRecords,
		DisableWriteSync:  true,
	})
	if err != nil {
		t.Fatal(err)
	}

	oldPrefix := "OLD-RESURRECT-"
	for keyIndex := 0; keyIndex < cfg.keys; keyIndex++ {
		key := fmt.Sprintf("key-%04d", keyIndex)
		oldValue := []byte(fmt.Sprintf("%s%04d", oldPrefix, keyIndex))
		if _, err := engine.PutWithExpiry(key, oldValue, time.Now().Add(-time.Hour)); err != nil {
			t.Fatal(err)
		}
		initialValue := []byte(fmt.Sprintf("new-initial-%04d", keyIndex))
		if _, err := engine.Put(key, initialValue, time.Hour); err != nil {
			t.Fatal(err)
		}
	}

	var expectedMu sync.Mutex
	expectedVersion := make([]uint64, cfg.keys)
	expectedValue := make([][]byte, cfg.keys)
	recordExpected := func(keyIndex int, version uint64, value []byte) {
		expectedMu.Lock()
		defer expectedMu.Unlock()
		if version > expectedVersion[keyIndex] {
			expectedVersion[keyIndex] = version
			expectedValue[keyIndex] = cloneBytes(value)
		}
	}

	var violations atomic.Int64
	reportViolation := func(format string, args ...any) {
		violations.Add(1)
		t.Errorf(format, args...)
	}

	stop := make(chan struct{})
	var workerWG sync.WaitGroup

	for readerID := 0; readerID < cfg.readers; readerID++ {
		workerWG.Add(1)
		go func(readerID int) {
			defer workerWG.Done()
			for {
				select {
				case <-stop:
					return
				default:
				}
				keyIndex := int(time.Now().UnixNano()%int64(cfg.keys)+int64(readerID)) % cfg.keys
				key := fmt.Sprintf("key-%04d", keyIndex)
				value, err := engine.Get(key)
				if err != nil {
					if !errors.Is(err, ErrNotFound) {
						reportViolation("reader %d Get %s: %v", readerID, key, err)
					}
					continue
				}
				if bytes.HasPrefix(value, []byte(oldPrefix)) {
					reportViolation("old expired value resurrected: key=%s value=%q", key, value)
				}
				if !bytes.HasPrefix(value, []byte("new-initial-")) && !bytes.HasPrefix(value, []byte("live-w")) {
					reportViolation("unexpected visible value for %s: %q", key, value)
				}
			}
		}(readerID)
	}

	for cleanerID := 0; cleanerID < cfg.cleaners; cleanerID++ {
		workerWG.Add(1)
		go func(cleanerID int) {
			defer workerWG.Done()
			ticker := time.NewTicker(time.Millisecond)
			defer ticker.Stop()
			for {
				select {
				case <-stop:
					return
				case <-ticker.C:
					if _, err := engine.Cleanup(context.Background()); err != nil {
						reportViolation("cleaner %d: %v", cleanerID, err)
					}
				}
			}
		}(cleanerID)
	}

	var writerWG sync.WaitGroup
	for writerID := 0; writerID < cfg.writers; writerID++ {
		writerWG.Add(1)
		go func(writerID int) {
			defer writerWG.Done()
			for round := 0; round < cfg.rounds; round++ {
				for keyIndex := 0; keyIndex < cfg.keys; keyIndex++ {
					key := fmt.Sprintf("key-%04d", keyIndex)
					value := []byte(fmt.Sprintf("live-w%02d-r%02d-k%04d", writerID, round, keyIndex))
					version, err := engine.Put(key, value, time.Hour)
					if err != nil {
						reportViolation("writer %d put %s: %v", writerID, key, err)
						continue
					}
					recordExpected(keyIndex, version, value)
				}
			}
		}(writerID)
	}

	writerWG.Wait()
	close(stop)
	workerWG.Wait()

	if violations.Load() != 0 {
		t.Fatalf("concurrency violations: %d", violations.Load())
	}

	finalReport, err := engine.Cleanup(context.Background())
	if err != nil {
		t.Fatalf("final cleanup: %v", err)
	}
	t.Logf("final cleanup batches=%d removed=%d sequences=%v", finalReport.Batches, finalReport.ItemsRemoved, finalReport.BatchSequences)

	expectedMu.Lock()
	for keyIndex := 0; keyIndex < cfg.keys; keyIndex++ {
		key := fmt.Sprintf("key-%04d", keyIndex)
		want := expectedValue[keyIndex]
		got, err := engine.Get(key)
		if err != nil {
			t.Fatalf("final Get %s: %v", key, err)
		}
		if !bytes.Equal(got, want) {
			t.Fatalf("final state mismatch %s: got %q want %q", key, got, want)
		}
	}
	expectedMu.Unlock()
	assertRawValuesAbsent(t, engine, oldPrefix)

	if err := engine.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	for restart := 0; restart < 2; restart++ {
		reopened, err := Open(Options{
			Dir:               dir,
			MaxSegmentRecords: cfg.segmentRecords,
			DisableWriteSync:  true,
		})
		if err != nil {
			t.Fatalf("restart %d Open: %v", restart, err)
		}
		if _, err := reopened.Cleanup(context.Background()); err != nil {
			t.Fatalf("restart %d cleanup: %v", restart, err)
		}

		expectedMu.Lock()
		for keyIndex := 0; keyIndex < cfg.keys; keyIndex++ {
			key := fmt.Sprintf("key-%04d", keyIndex)
			got, err := reopened.Get(key)
			if err != nil {
				t.Fatalf("restart %d Get %s: %v", restart, key, err)
			}
			if !bytes.Equal(got, expectedValue[keyIndex]) {
				t.Fatalf("restart %d state mismatch %s: got %q want %q", restart, key, got, expectedValue[keyIndex])
			}
		}
		expectedMu.Unlock()
		assertRawValuesAbsent(t, reopened, oldPrefix)
		if err := reopened.Close(); err != nil {
			t.Fatalf("restart %d close: %v", restart, err)
		}
	}
}

func BenchmarkConcurrentPointQueriesAndCleanup(b *testing.B) {
	dir := b.TempDir()
	engine, err := Open(Options{Dir: dir, MaxSegmentRecords: 256, DisableWriteSync: true})
	if err != nil {
		b.Fatal(err)
	}
	defer engine.Close()

	const keys = 256
	for keyIndex := 0; keyIndex < keys; keyIndex++ {
		key := fmt.Sprintf("key-%04d", keyIndex)
		if _, err := engine.Put(key, []byte(fmt.Sprintf("value-%04d", keyIndex)), time.Hour); err != nil {
			b.Fatal(err)
		}
	}

	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		index := 0
		for pb.Next() {
			key := fmt.Sprintf("key-%04d", index%keys)
			index++
			if _, err := engine.Get(key); err != nil {
				b.Error(err)
			}
		}
	})
}
