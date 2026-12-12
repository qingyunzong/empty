package tsrange

import (
	"fmt"
	"math"
	"math/rand"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func newTestStore(t *testing.T, checkpoint int) *Store {
	t.Helper()
	if checkpoint <= 0 {
		checkpoint = 8
	}
	store, err := Open(Options{Dir: t.TempDir(), CheckpointRecords: checkpoint})
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() {
		_ = store.Close()
	})
	return store
}

func sampleRecord(index int64) Record {
	return Record{
		Timestamp: index,
		EntityID:  fmt.Sprintf("entity-%02d", index%17),
		Value:     float64(index)*0.5 + 1.25,
	}
}

func appendSampleRecords(t *testing.T, store *Store, count int) {
	t.Helper()
	for index := 0; index < count; index++ {
		if _, err := store.Append(sampleRecord(int64(index))); err != nil {
			t.Fatalf("Append %d: %v", index, err)
		}
	}
}

func TestAppendAndQueryRange(t *testing.T) {
	store := newTestStore(t, 4)
	const count = 1000
	appendSampleRecords(t, store, count)

	stats := store.Stats()
	if stats.Records != count {
		t.Fatalf("Records = %d, want %d", stats.Records, count)
	}
	if stats.IndexEntries != count/4 {
		t.Fatalf("IndexEntries = %d, want %d", stats.IndexEntries, count/4)
	}
	if !stats.MonotonicTimestamps {
		t.Fatal("monotonic sequential append was marked unordered")
	}

	records, err := store.QueryRange(100, 200)
	if err != nil {
		t.Fatalf("QueryRange: %v", err)
	}
	if len(records) != 100 {
		t.Fatalf("QueryRange count = %d, want 100", len(records))
	}
	for offset, record := range records {
		expected := sampleRecord(int64(100 + offset))
		if record != expected {
			t.Fatalf("record %d = %+v, want %+v", offset, record, expected)
		}
	}

	inclusive, err := store.QueryRangeInclusive(100, 200)
	if err != nil {
		t.Fatalf("QueryRangeInclusive: %v", err)
	}
	if len(inclusive) != 101 || inclusive[0].Timestamp != 100 || inclusive[100].Timestamp != 200 {
		t.Fatalf("inclusive query returned %d records; endpoints %d/%d", len(inclusive), inclusive[0].Timestamp, inclusive[len(inclusive)-1].Timestamp)
	}

	entityRecords, err := store.QueryEntityRange("entity-03", 0, 100)
	if err != nil {
		t.Fatalf("QueryEntityRange: %v", err)
	}
	wantEntity := []int64{3, 20, 37, 54, 71, 88}
	if len(entityRecords) != len(wantEntity) {
		t.Fatalf("entity count = %d, want %d", len(entityRecords), len(wantEntity))
	}
	for index, timestamp := range wantEntity {
		if entityRecords[index].Timestamp != timestamp {
			t.Fatalf("entity record %d timestamp = %d, want %d", index, entityRecords[index].Timestamp, timestamp)
		}
	}

	if empty, err := store.QueryRange(5000, 6000); err != nil || len(empty) != 0 {
		t.Fatalf("empty range = (%d records, %v), want (0, nil)", len(empty), err)
	}
	if _, err := store.QueryRange(10, 9); err == nil {
		t.Fatal("expected error for reversed interval")
	}

	if err := store.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	dataDir := store.Path()[:len(store.Path())-len(defaultFileName)-1]
	reopened, err := Open(Options{Dir: dataDir, CheckpointRecords: 4})
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	t.Cleanup(func() { _ = reopened.Close() })
	if reopened.Stats().Records != count {
		t.Fatalf("reopened Records = %d, want %d", reopened.Stats().Records, count)
	}
	records, err = reopened.QueryRange(100, 200)
	if err != nil {
		t.Fatalf("reopened QueryRange: %v", err)
	}
	if len(records) != 100 || records[0].Timestamp != 100 || records[99].Timestamp != 199 {
		t.Fatalf("reopened query returned %d records", len(records))
	}
}

func TestConcurrentAppendAndRead(t *testing.T) {
	store := newTestStore(t, 16)

	const writers = 16
	const recordsPerWriter = 250
	const readers = 8

	var timestampCounter atomic.Int64
	var appendErrors atomic.Int32
	var queryErrors atomic.Int32
	var queryCount atomic.Int64
	stop := make(chan struct{})

	var readerWait sync.WaitGroup
	for reader := 0; reader < readers; reader++ {
		readerWait.Add(1)
		go func(seed int64) {
			defer readerWait.Done()
			rng := rand.New(rand.NewSource(seed))
			for {
				select {
				case <-stop:
					return
				default:
				}
				start := rng.Int63n(writers * recordsPerWriter)
				records, err := store.QueryRange(start, start+128)
				if err != nil {
					queryErrors.Add(1)
					t.Errorf("concurrent QueryRange: %v", err)
					return
				}
				queryCount.Add(int64(len(records)))
			}
		}(int64(reader + 1))
	}

	var writerWait sync.WaitGroup
	for writer := 0; writer < writers; writer++ {
		writerWait.Add(1)
		go func(writerID int) {
			defer writerWait.Done()
			for index := 0; index < recordsPerWriter; index++ {
				timestamp := timestampCounter.Add(1) - 1
				record := Record{
					Timestamp: timestamp,
					EntityID:  fmt.Sprintf("writer-%02d-record-%04d", writerID, index),
					Value:     float64(timestamp),
				}
				if _, err := store.Append(record); err != nil {
					appendErrors.Add(1)
					t.Errorf("concurrent Append %d/%d: %v", writerID, index, err)
					return
				}
			}
		}(writer)
	}
	writerWait.Wait()
	close(stop)
	readerWait.Wait()

	if appendErrors.Load() != 0 || queryErrors.Load() != 0 {
		t.Fatalf("append errors=%d query errors=%d", appendErrors.Load(), queryErrors.Load())
	}

	const expectedRecords = writers * recordsPerWriter
	if stats := store.Stats(); stats.Records != expectedRecords {
		t.Fatalf("Records = %d, want %d", stats.Records, expectedRecords)
	}

	all, err := store.Query(QueryOptions{
		Start:        math.MinInt64,
		End:          math.MaxInt64,
		IncludeStart: true,
		IncludeEnd:   true,
	})
	if err != nil {
		t.Fatalf("Query all: %v", err)
	}
	if len(all) != expectedRecords {
		t.Fatalf("all records = %d, want %d", len(all), expectedRecords)
	}

	seenEntities := make(map[string]struct{}, expectedRecords)
	for _, record := range all {
		if _, exists := seenEntities[record.EntityID]; exists {
			t.Fatalf("duplicate entity id %q", record.EntityID)
		}
		seenEntities[record.EntityID] = struct{}{}
	}
}

func TestAppendSyncAndCloseReopen(t *testing.T) {
	dir := t.TempDir()
	store, err := Open(Options{Dir: dir, CheckpointRecords: 2})
	if err != nil {
		t.Fatal(err)
	}
	for index := 0; index < 37; index++ {
		if _, err := store.AppendSync(sampleRecord(int64(index))); err != nil {
			t.Fatalf("AppendSync %d: %v", index, err)
		}
	}
	if err := store.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	reopened, err := Open(Options{Dir: dir, CheckpointRecords: 2})
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer func() { _ = reopened.Close() }()
	if reopened.Stats().Records != 37 {
		t.Fatalf("records = %d, want 37", reopened.Stats().Records)
	}
	records, err := reopened.QueryRange(30, 37)
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 7 || records[0].Timestamp != 30 || records[6].Timestamp != 36 {
		t.Fatalf("tail query = %d records", len(records))
	}
}

func TestCloseIsIdempotentAndRejectsOperations(t *testing.T) {
	store := newTestStore(t, 4)
	if err := store.Close(); err != nil {
		t.Fatalf("first Close: %v", err)
	}
	if err := store.Close(); err != nil {
		t.Fatalf("second Close = %v, want nil", err)
	}
	if _, err := store.Append(sampleRecord(0)); err != ErrClosed {
		t.Fatalf("Append after Close error = %v, want ErrClosed", err)
	}
	if _, err := store.QueryRange(0, 1); err != ErrClosed {
		t.Fatalf("Query after Close error = %v, want ErrClosed", err)
	}
	if err := store.Sync(); err != ErrClosed {
		t.Fatalf("Sync after Close error = %v, want ErrClosed", err)
	}
}

func TestInvalidOptionsAndRecord(t *testing.T) {
	if _, err := Open(Options{Dir: ""}); err == nil {
		t.Fatal("Open with empty Dir succeeded")
	}
	store := newTestStore(t, 4)
	longEntity := make([]byte, maxEntityLength+1)
	if _, err := store.Append(Record{Timestamp: 1, EntityID: string(longEntity)}); err == nil {
		t.Fatal("Append with oversized EntityID succeeded")
	}
}

func TestQueryLatencySmallSmoke(t *testing.T) {
	store := newTestStore(t, 32)
	appendSampleRecords(t, store, 10_000)
	start := time.Now()
	records, err := store.QueryRange(5_000, 6_000)
	elapsed := time.Since(start)
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 1000 {
		t.Fatalf("count = %d, want 1000", len(records))
	}
	if elapsed > 5*time.Millisecond {
		t.Fatalf("small query took %s", elapsed)
	}
}
