package txkv_test

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"math/rand"
	"sort"
	"strings"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-bd3f929951/intervallock"
	"prescreen.local/ps-bd3f929951/txkv"
)

const stressKeyCount = 64

func stressKey(index int) string {
	return fmt.Sprintf("k-%03d", index)
}

type committedOracle struct {
	mu     sync.RWMutex
	values map[string][]byte
}

func newCommittedOracle() *committedOracle {
	return &committedOracle{values: make(map[string][]byte)}
}

func (o *committedOracle) Commit(info txkv.CommitInfo) {
	o.mu.Lock()
	defer o.mu.Unlock()
	for _, change := range info.Changes {
		switch change.Kind {
		case txkv.ChangePut:
			o.values[change.Key] = append([]byte(nil), change.Value...)
		case txkv.ChangeDelete:
			delete(o.values, change.Key)
		}
	}
}

func (o *committedOracle) Snapshot(r intervallock.Range) []txkv.KeyValue {
	o.mu.RLock()
	defer o.mu.RUnlock()
	rows := make([]txkv.KeyValue, 0, len(o.values))
	for key, value := range o.values {
		if r.ContainsKey(key) {
			rows = append(rows, txkv.KeyValue{Key: key, Value: append([]byte(nil), value...)})
		}
	}
	sort.Slice(rows, func(i, j int) bool { return rows[i].Key < rows[j].Key })
	return rows
}

func randomStressRange(rng *rand.Rand) intervallock.Range {
	switch rng.Intn(4) {
	case 0:
		low := rng.Intn(stressKeyCount)
		high := low + 1 + rng.Intn(stressKeyCount-low)
		return intervallock.HalfOpenRange(stressKey(low), stressKey(high))
	case 1:
		prefixes := []string{
			"k-0", "k-00", "k-01", "k-02", "k-03",
			"k-04", "k-05", "k-06", "k-07", "k-08", "k-09",
		}
		return intervallock.PrefixRange(prefixes[rng.Intn(len(prefixes))])
	case 2:
		return intervallock.PointRange(stressKey(rng.Intn(stressKeyCount)))
	default:
		low := rng.Intn(stressKeyCount)
		high := low + rng.Intn(stressKeyCount-low)
		return intervallock.ClosedRange(stressKey(low), stressKey(high))
	}
}

func sameKeyValues(got, want []txkv.KeyValue) bool {
	if len(got) != len(want) {
		return false
	}
	for i := range got {
		if got[i].Key != want[i].Key || !bytes.Equal(got[i].Value, want[i].Value) {
			return false
		}
	}
	return true
}

func formatRows(rows []txkv.KeyValue) string {
	parts := make([]string, 0, len(rows))
	for _, row := range rows {
		parts = append(parts, fmt.Sprintf("%s=%q", row.Key, row.Value))
	}
	return "[" + strings.Join(parts, ", ") + "]"
}

func TestRandomRangePointWriteCrossStress(t *testing.T) {
	writers := 16
	scanners := 16
	iterations := 120
	if testing.Short() {
		writers = 4
		scanners = 4
		iterations = 25
	}

	dir := t.TempDir()
	oracle := newCommittedOracle()
	db, err := txkv.Open(dir, txkv.WithCommitObserver(oracle.Commit))
	if err != nil {
		t.Fatalf("open stress store: %v", err)
	}
	t.Cleanup(func() { _ = db.Close() })

	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Minute)
	defer cancel()

	for i := 0; i < stressKeyCount; i++ {
		key := stressKey(i)
		value := []byte(fmt.Sprintf("seed-%03d", i))
		if err := db.WithTx(ctx, func(tx *txkv.Tx) error {
			return tx.Put(ctx, key, value)
		}); err != nil {
			t.Fatalf("seed %s: %v", key, err)
		}
	}

	var wg sync.WaitGroup
	var failureMu sync.Mutex
	var failures []string
	recordFailure := func(format string, args ...any) {
		failureMu.Lock()
		defer failureMu.Unlock()
		failures = append(failures, fmt.Sprintf(format, args...))
	}

	for g := 0; g < writers; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(0x51A7E) + int64(g)*1000003))
			for i := 0; i < iterations; i++ {
				if ctx.Err() != nil {
					recordFailure("writer %d stopped by context: %v", g, ctx.Err())
					return
				}
				key := stressKey(rng.Intn(stressKeyCount))
				rollback := rng.Intn(100) < 18
				deleteOperation := rng.Intn(100) < 22

				if rollback {
					tx, beginErr := db.Begin()
					if beginErr != nil {
						recordFailure("writer %d begin: %v", g, beginErr)
						return
					}
					var operationErr error
					if deleteOperation {
						operationErr = tx.Delete(ctx, key)
					} else {
						value := []byte(fmt.Sprintf("rollback-%d-%d-%d", g, i, rng.Intn(1<<20)))
						operationErr = tx.Put(ctx, key, value)
					}
					rollbackErr := tx.Rollback()
					if operationErr != nil {
						recordFailure("rollback writer %d op key %s: %v", g, key, operationErr)
						return
					}
					if rollbackErr != nil {
						recordFailure("rollback writer %d key %s: %v", g, key, rollbackErr)
						return
					}
					continue
				}

				value := []byte(fmt.Sprintf("write-%d-%d-%d", g, i, rng.Intn(1<<20)))
				err := db.WithTx(ctx, func(tx *txkv.Tx) error {
					if deleteOperation {
						return tx.Delete(ctx, key)
					}
					return tx.Put(ctx, key, value)
				})
				if err != nil {
					if errors.Is(err, intervallock.ErrDeadlock) {
						recordFailure("unexpected deadlock in single-operation writer %d: %v", g, err)
					} else {
						recordFailure("writer %d key %s: %v", g, key, err)
					}
					return
				}
			}
		}(g)
	}

	for g := 0; g < scanners; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(0x5048414e) + int64(g)*99991))
			for i := 0; i < iterations; i++ {
				if ctx.Err() != nil {
					recordFailure("scanner %d stopped by context: %v", g, ctx.Err())
					return
				}
				r := randomStressRange(rng)
				tx, err := db.Begin()
				if err != nil {
					recordFailure("scanner %d begin: %v", g, err)
					return
				}
				rows, scanErr := tx.Scan(ctx, r)
				if scanErr != nil {
					_ = tx.Rollback()
					if errors.Is(scanErr, intervallock.ErrDeadlock) {
						recordFailure("unexpected deadlock in scanner %d: %v", g, scanErr)
					} else {
						recordFailure("scanner %d range %s: %v", g, rangeString(r), scanErr)
					}
					return
				}
				want := oracle.Snapshot(r)
				if !sameKeyValues(rows, want) {
					_ = tx.Rollback()
					recordFailure("phantom/read mismatch scanner=%d range=%s\n got:  %s\n want: %s",
						g, rangeString(r), formatRows(rows), formatRows(want))
					return
				}
				if err := tx.Commit(); err != nil {
					recordFailure("scanner %d commit range %s: %v", g, rangeString(r), err)
					return
				}
			}
		}(g)
	}

	wg.Wait()
	cancel()

	if len(failures) > 0 {
		limit := len(failures)
		if limit > 10 {
			limit = 10
		}
		t.Fatalf("random cross stress failed with %d errors:\n%s", len(failures), strings.Join(failures[:limit], "\n"))
	}
	if err := ctx.Err(); err != nil && !errors.Is(err, context.Canceled) {
		t.Fatalf("stress context ended abnormally: %v", err)
	}
	stats := db.Locks().Stats()
	if stats.ActiveLocks != 0 || stats.WaitingWaiters != 0 {
		t.Fatalf("lock table not drained after stress: %+v", stats)
	}
	if stats.DeadlocksBroken != 0 {
		t.Fatalf("main cross workload produced deadlock breaks: %+v", stats)
	}
}

func rangeString(r intervallock.Range) string {
	if r.High.Unbounded {
		return fmt.Sprintf("[%q, +inf)", r.Low.Key)
	}
	return fmt.Sprintf("[%q,%q) inclusiveLow=%v inclusiveHigh=%v",
		r.Low.Key, r.High.Key, r.Low.Inclusive, r.High.Inclusive)
}
