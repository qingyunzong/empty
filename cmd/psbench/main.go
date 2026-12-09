package main

import (
	"bytes"
	"context"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"sync/atomic"
	"time"

	"prescreen.local/ps-da32f4c3eb/recovery"
	"prescreen.local/ps-da32f4c3eb/walbacklog"
	"prescreen.local/ps-da32f4c3eb/writeflow"
)

func main() {
	writes := flag.Int("writes", 120000, "total concurrent Write calls")
	producers := flag.Int("producers", 8, "producer goroutines")
	payloadSize := flag.Int("payload", 256, "payload bytes per write")
	walPath := flag.String("wal", "", "WAL path; creates a temporary file when empty")
	skipRepairDemo := flag.Bool("skip-repair-demo", false, "skip appending and repairing a simulated half batch")
	flag.Parse()

	if *writes <= 0 || *producers <= 0 || *payloadSize <= 0 {
		fmt.Fprintln(os.Stderr, "writes, producers and payload must be positive")
		os.Exit(2)
	}

	path := *walPath
	var cleanupDir string
	if path == "" {
		dir, err := os.MkdirTemp(os.Getenv("TMPDIR"), "psbench-*")
		if err != nil {
			fmt.Fprintf(os.Stderr, "create temp WAL directory: %v\n", err)
			os.Exit(1)
		}
		cleanupDir = dir
		path = filepath.Join(dir, "bench.wal")
	}
	defer func() {
		if cleanupDir != "" {
			_ = os.RemoveAll(cleanupDir)
		}
	}()

	config := writeflow.DefaultConfig(path)
	config.CheckWorkers = runtime.GOMAXPROCS(0)
	config.PipelineCapacity = 16384
	config.BatchRecords = 256
	config.BatchBytes = 4 << 20
	config.BatchMaxAge = time.Hour
	config.ThrottleInterval = 0
	config.SyncBoundary = false
	config.Throttle = walbacklog.Config{
		InitialRate:   10_000_000,
		MinRate:       100_000,
		MaxRate:       100_000_000,
		Burst:         1_000_000,
		TargetBacklog: 100_000_000,
		LowBacklog:    10_000_000,
		HardBacklog:   1_000_000_000,
		IncreaseRate:  1_000_000,
	}

	engine, err := writeflow.New(config)
	if err != nil {
		fmt.Fprintf(os.Stderr, "create engine: %v\n", err)
		os.Exit(1)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Minute)
	defer cancel()

	perProducer := *writes / *producers
	remainder := *writes % *producers
	var nextID atomic.Uint64
	var failures atomic.Int64
	var failMu sync.Mutex
	var firstFailure error
	var wg sync.WaitGroup

	start := time.Now()
	for producer := 0; producer < *producers; producer++ {
		count := perProducer
		if producer < remainder {
			count++
		}
		wg.Add(1)
		go func(count int) {
			defer wg.Done()
			for index := 0; index < count; index++ {
				id := int(nextID.Add(1) - 1)
				payload := bytes.Repeat([]byte{byte(id*7 + index)}, *payloadSize)
				if _, err := engine.Write(ctx, payload); err != nil {
					failures.Add(1)
					failMu.Lock()
					if firstFailure == nil {
						firstFailure = err
					}
					failMu.Unlock()
					return
				}
			}
		}(count)
	}
	wg.Wait()
	writeElapsed := time.Since(start)

	closeCtx, closeCancel := context.WithTimeout(context.Background(), 2*time.Minute)
	if err := engine.Close(closeCtx); err != nil {
		closeCancel()
		fmt.Fprintf(os.Stderr, "close engine: %v\n", err)
		os.Exit(1)
	}
	closeCancel()

	if failures.Load() != 0 {
		fmt.Fprintf(os.Stderr, "pressure failures=%d first=%v\n", failures.Load(), firstFailure)
		os.Exit(1)
	}
	if _, err := recovery.Verify(context.Background(), path, nil); err != nil {
		fmt.Fprintf(os.Stderr, "WAL verification: %v\n", err)
		os.Exit(1)
	}

	writeRate := float64(*writes) / writeElapsed.Seconds()
	stats := engine.ThrottleStats()
	fmt.Printf("PSBENCH writes=%d producers=%d payload=%dB write_rate=%.0f writes/s elapsed=%s admitted=%d backlog=%d wal_verify=OK\n",
		*writes, *producers, *payloadSize, writeRate, writeElapsed.Round(time.Millisecond), stats.AdmittedRequests, stats.Backlog)

	if *skipRepairDemo {
		return
	}

	crashWriter, err := recovery.OpenWriter(path)
	if err != nil {
		fmt.Fprintf(os.Stderr, "open WAL for repair demo: %v\n", err)
		os.Exit(1)
	}
	const halfBatchID = uint64(9_000_000)
	for seq := uint32(0); seq < 3; seq++ {
		payload := bytes.Repeat([]byte{byte(seq + 1)}, 512)
		if _, err := crashWriter.AppendData(halfBatchID, seq, payload); err != nil {
			fmt.Fprintf(os.Stderr, "append simulated half batch: %v\n", err)
			os.Exit(1)
		}
	}
	if err := crashWriter.Close(); err != nil {
		fmt.Fprintf(os.Stderr, "close simulated WAL: %v\n", err)
		os.Exit(1)
	}

	repairResult, err := recovery.Repair(context.Background(), recovery.DefaultConfig(path))
	if err != nil {
		fmt.Fprintf(os.Stderr, "repair half batch: %v\n", err)
		os.Exit(1)
	}
	if _, err := recovery.Verify(context.Background(), path, nil); err != nil {
		fmt.Fprintf(os.Stderr, "post-repair verification: %v\n", err)
		os.Exit(1)
	}
	fmt.Printf("REPAIR half_batches_repaired=%d records=%d truncated=%d post_verify=OK\n",
		len(repairResult.RepairedBatches), repairResult.RepairedBatches[0].Records, repairResult.TruncatedTo)
}
