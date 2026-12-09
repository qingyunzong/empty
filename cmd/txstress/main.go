package main

import (
	"bytes"
	"context"
	"errors"
	"flag"
	"fmt"
	"math/rand"
	"os"
	"sort"
	"strings"
	"sync"
	"time"

	"prescreen.local/ps-bd3f929951/intervallock"
	"prescreen.local/ps-bd3f929951/txkv"
)

type oracle struct {
	mu     sync.RWMutex
	values map[string][]byte
}

func newOracle() *oracle {
	return &oracle{values: make(map[string][]byte)}
}

func (o *oracle) Commit(info txkv.CommitInfo) {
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

func (o *oracle) Snapshot(r intervallock.Range) []txkv.KeyValue {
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

type failures struct {
	mu       sync.Mutex
	messages []string
}

func (f *failures) add(format string, args ...any) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.messages = append(f.messages, fmt.Sprintf(format, args...))
}

func keyName(index int) string {
	return fmt.Sprintf("k-%06d", index)
}

func randomRange(rng *rand.Rand, keyCount int) intervallock.Range {
	switch rng.Intn(4) {
	case 0:
		low := rng.Intn(keyCount)
		high := low + 1 + rng.Intn(keyCount-low)
		return intervallock.HalfOpenRange(keyName(low), keyName(high))
	case 1:
		return intervallock.PrefixRange("k-0")
	case 2:
		return intervallock.PointRange(keyName(rng.Intn(keyCount)))
	default:
		low := rng.Intn(keyCount)
		high := low + rng.Intn(keyCount-low)
		return intervallock.ClosedRange(keyName(low), keyName(high))
	}
}

func rowsEqual(got, want []txkv.KeyValue) bool {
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

func main() {
	dir := flag.String("dir", "", "WAL/data directory (default: a new directory under $TMPDIR)")
	writers := flag.Int("writers", 32, "concurrent point-write transactions")
	scanners := flag.Int("scanners", 32, "concurrent range-scan transactions")
	iterations := flag.Int("iterations", 200, "operations per goroutine")
	keyCount := flag.Int("keys", 128, "size of the random key universe")
	timeout := flag.Duration("timeout", 10*time.Minute, "whole workload timeout")
	flag.Parse()

	if *dir == "" {
		tempRoot := os.Getenv("TMPDIR")
		if tempRoot == "" {
			tempRoot = os.TempDir()
		}
		created, err := os.MkdirTemp(tempRoot, "txstress-*")
		if err != nil {
			fmt.Fprintf(os.Stderr, "create stress directory: %v\n", err)
			os.Exit(2)
		}
		*dir = created
	}
	if err := os.MkdirAll(*dir, 0o755); err != nil {
		fmt.Fprintf(os.Stderr, "create data directory: %v\n", err)
		os.Exit(2)
	}

	ctx, cancel := context.WithTimeout(context.Background(), *timeout)
	defer cancel()

	oracle := newOracle()
	db, err := txkv.Open(*dir, txkv.WithCommitObserver(oracle.Commit))
	if err != nil {
		fmt.Fprintf(os.Stderr, "open store: %v\n", err)
		os.Exit(2)
	}
	defer db.Close()

	start := time.Now()
	for i := 0; i < *keyCount; i++ {
		key := keyName(i)
		value := []byte(fmt.Sprintf("seed-%04d", i))
		if err := db.WithTx(ctx, func(tx *txkv.Tx) error {
			return tx.Put(ctx, key, value)
		}); err != nil {
			fmt.Fprintf(os.Stderr, "seed %s: %v\n", key, err)
			os.Exit(2)
		}
	}

	var wg sync.WaitGroup
	var problems failures

	for g := 0; g < *writers; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(0x57524954) + int64(g)*1000003))
			for i := 0; i < *iterations; i++ {
				if ctx.Err() != nil {
					problems.add("writer %d stopped: %v", g, ctx.Err())
					return
				}
				key := keyName(rng.Intn(*keyCount))
				rollback := rng.Intn(100) < 18
				deleteOperation := rng.Intn(100) < 22
				if rollback {
					tx, beginErr := db.Begin()
					if beginErr != nil {
						problems.add("writer %d begin: %v", g, beginErr)
						return
					}
					var opErr error
					if deleteOperation {
						opErr = tx.Delete(ctx, key)
					} else {
						opErr = tx.Put(ctx, key, []byte(fmt.Sprintf("rb-%d-%d", g, i)))
					}
					if opErr != nil {
						_ = tx.Rollback()
						problems.add("rollback writer %d key %s: %v", g, key, opErr)
						return
					}
					if rbErr := tx.Rollback(); rbErr != nil {
						problems.add("rollback writer %d key %s: %v", g, key, rbErr)
						return
					}
					continue
				}

				value := []byte(fmt.Sprintf("w-%d-%d-%d", g, i, rng.Intn(1<<20)))
				err := db.WithTx(ctx, func(tx *txkv.Tx) error {
					if deleteOperation {
						return tx.Delete(ctx, key)
					}
					return tx.Put(ctx, key, value)
				})
				if err != nil {
					if errors.Is(err, intervallock.ErrDeadlock) {
						problems.add("unexpected deadlock: %v", err)
					} else {
						problems.add("writer %d key %s: %v", g, key, err)
					}
					return
				}
			}
		}(g)
	}

	for g := 0; g < *scanners; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(0x53414e) + int64(g)*99991))
			for i := 0; i < *iterations; i++ {
				if ctx.Err() != nil {
					problems.add("scanner %d stopped: %v", g, ctx.Err())
					return
				}
				r := randomRange(rng, *keyCount)
				tx, err := db.Begin()
				if err != nil {
					problems.add("scanner %d begin: %v", g, err)
					return
				}
				rows, scanErr := tx.Scan(ctx, r)
				if scanErr != nil {
					_ = tx.Rollback()
					problems.add("scanner %d scan: %v", g, scanErr)
					return
				}
				want := oracle.Snapshot(r)
				if !rowsEqual(rows, want) {
					_ = tx.Rollback()
					problems.add("phantom/mismatch scanner=%d range=%s\n got:  %s\n want: %s",
						g, rangeString(r), formatRows(rows), formatRows(want))
					return
				}
				if err := tx.Commit(); err != nil {
					problems.add("scanner %d commit: %v", g, err)
					return
				}
			}
		}(g)
	}

	wg.Wait()
	elapsed := time.Since(start)
	stats := db.Locks().Stats()

	fmt.Printf("stress directory: %s\n", *dir)
	fmt.Printf("elapsed=%s writers=%d scanners=%d iterations=%d keys=%d\n",
		elapsed, *writers, *scanners, *iterations, *keyCount)
	fmt.Printf("lock stats: active=%d waiting=%d granted=%d released=%d deadlocks_broken=%d\n",
		stats.ActiveLocks, stats.WaitingWaiters, stats.TotalGranted, stats.TotalReleased, stats.DeadlocksBroken)

	if len(problems.messages) > 0 {
		limit := len(problems.messages)
		if limit > 20 {
			limit = 20
		}
		fmt.Fprintf(os.Stderr, "stress failed with %d problems:\n%s\n",
			len(problems.messages), strings.Join(problems.messages[:limit], "\n"))
		os.Exit(1)
	}
	if stats.ActiveLocks != 0 || stats.WaitingWaiters != 0 || stats.DeadlocksBroken != 0 {
		fmt.Fprintf(os.Stderr, "lock table did not meet deadlock-free/drained condition: %+v\n", stats)
		os.Exit(1)
	}
	fmt.Println("PASS: no phantom read mismatch, no leaked waiters, no deadlock break")
}

func rangeString(r intervallock.Range) string {
	if r.High.Unbounded {
		return fmt.Sprintf("[%q,+inf)", r.Low.Key)
	}
	return fmt.Sprintf("[%q,%q]", r.Low.Key, r.High.Key)
}
