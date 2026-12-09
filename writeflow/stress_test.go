package writeflow_test

import (
	"context"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-da32f4c3eb/recovery"
	"prescreen.local/ps-da32f4c3eb/writeflow"
)

func TestEngineHighPressureSteadyThroughput(t *testing.T) {
	const producers = 8
	const perProducer = 8000
	const total = producers * perProducer
	const payloadSize = 256
	const minimumWriteRate = 5_000.0

	path := filepath.Join(t.TempDir(), "engine-pressure.wal")
	config := writeflow.DefaultConfig(path)
	config.CheckWorkers = 8
	config.PipelineCapacity = 16384
	config.BatchRecords = 256
	config.BatchBytes = 4 << 20
	config.BatchMaxAge = time.Hour
	config.ThrottleInterval = 0
	config.SyncBoundary = false
	config.Throttle = highThroughputThrottle()

	engine, err := writeflow.New(config)
	if err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 120*time.Second)
	defer cancel()

	var nextID atomic.Uint64
	var failures atomic.Int64
	var wg sync.WaitGroup
	writeStart := time.Now()
	wg.Add(producers)
	for producer := 0; producer < producers; producer++ {
		go func() {
			defer wg.Done()
			for index := 0; index < perProducer; index++ {
				id := int(nextID.Add(1) - 1)
				payload := enginePayload(id, payloadSize)
				if _, err := engine.Write(ctx, payload); err != nil {
					failures.Add(1)
					t.Errorf("write %d: %v", id, err)
					return
				}
			}
		}()
	}
	wg.Wait()
	writeElapsed := time.Since(writeStart)

	closeCtx, closeCancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer closeCancel()
	if err := engine.Close(closeCtx); err != nil {
		t.Fatalf("close pressure engine: %v", err)
	}

	if failures.Load() != 0 {
		t.Fatalf("write failures: %d", failures.Load())
	}
	if _, err := recovery.Verify(context.Background(), path, nil); err != nil {
		t.Fatalf("verify pressure WAL: %v", err)
	}
	stats := engine.ThrottleStats()
	if stats.Backlog != 0 {
		t.Fatalf("backlog after drain = %d, want 0", stats.Backlog)
	}

	writeRate := float64(total) / writeElapsed.Seconds()
	t.Logf("engine pressure: writes=%d payload=%dB write_rate=%.0f writes/s elapsed=%dms admitted=%d",
		total, payloadSize, writeRate, writeElapsed.Milliseconds(), stats.AdmittedRequests)
	if writeRate < minimumWriteRate {
		t.Fatalf("steady engine write rate %.0f/s below target %.0f/s", writeRate, minimumWriteRate)
	}
}
