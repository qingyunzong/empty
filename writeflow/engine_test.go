package writeflow_test

import (
	"context"
	"path/filepath"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-da32f4c3eb/recovery"
	"prescreen.local/ps-da32f4c3eb/walbacklog"
	"prescreen.local/ps-da32f4c3eb/writeflow"
)

func highThroughputThrottle() walbacklog.Config {
	return walbacklog.Config{
		InitialRate:   10_000_000,
		MinRate:       100_000,
		MaxRate:       100_000_000,
		Burst:         1_000_000,
		TargetBacklog: 100_000_000,
		LowBacklog:    10_000_000,
		HardBacklog:   1_000_000_000,
		IncreaseRate:  1_000_000,
	}
}

func enginePayload(id int, size int) []byte {
	payload := make([]byte, size)
	for index := range payload {
		payload[index] = byte(id*17 + index*13 + index/8)
	}
	return payload
}

func TestEngineConcurrentWriteAndCrashRepair(t *testing.T) {
	path := filepath.Join(t.TempDir(), "engine.wal")
	config := writeflow.DefaultConfig(path)
	config.CheckWorkers = 4
	config.PipelineCapacity = 4096
	config.BatchRecords = 16
	config.BatchBytes = 1 << 20
	config.BatchMaxAge = time.Hour
	config.ThrottleInterval = time.Millisecond
	config.Throttle = highThroughputThrottle()

	engine, err := writeflow.New(config)
	if err != nil {
		t.Fatal(err)
	}

	const producers = 8
	const perProducer = 100
	const total = producers * perProducer
	results := make([]writeflow.WriteResult, total)
	var nextID atomic.Uint64
	var failures atomic.Int64
	var wg sync.WaitGroup

	writeCtx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()

	wg.Add(producers)
	for producer := 0; producer < producers; producer++ {
		go func() {
			defer wg.Done()
			for {
				id := int(nextID.Add(1) - 1)
				if id >= total {
					return
				}
				payload := enginePayload(id, 64+(id%512))
				result, writeErr := engine.Write(writeCtx, payload)
				if writeErr != nil {
					failures.Add(1)
					t.Errorf("write %d: %v", id, writeErr)
					return
				}
				results[id] = result
			}
		}()
	}
	wg.Wait()
	if failures.Load() != 0 {
		t.Fatalf("write failures: %d", failures.Load())
	}

	closeCtx, closeCancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer closeCancel()
	if err := engine.Close(closeCtx); err != nil {
		t.Fatalf("engine close: %v", err)
	}

	report, err := recovery.Scan(path)
	if err != nil {
		t.Fatal(err)
	}
	if report.Damaged {
		t.Fatalf("WAL damaged at %d: %s", report.DamageOffset, report.Reason)
	}
	if len(report.Batches) != total/config.BatchRecords {
		t.Fatalf("batches = %d, want %d", len(report.Batches), total/config.BatchRecords)
	}
	for _, batch := range report.Batches {
		if len(batch.Data) != config.BatchRecords {
			t.Fatalf("batch %d records = %d, want %d", batch.ID, len(batch.Data), config.BatchRecords)
		}
		boundary := batch.Terminal()
		if boundary == nil || boundary.Count != config.BatchRecords {
			t.Fatalf("batch %d boundary invalid: %+v", batch.ID, boundary)
		}
	}
	if _, err := recovery.Verify(context.Background(), path, nil); err != nil {
		t.Fatalf("verify engine WAL: %v", err)
	}
	stats := engine.ThrottleStats()
	if stats.AdmittedRequests != total {
		t.Fatalf("admitted = %d, want %d", stats.AdmittedRequests, total)
	}
	if stats.Backlog != 0 {
		t.Fatalf("committed backlog = %d, want 0", stats.Backlog)
	}

	crashWriter, err := recovery.OpenWriter(path)
	if err != nil {
		t.Fatal(err)
	}
	const crashBatchID = uint64(1000)
	for seq := uint32(0); seq < 3; seq++ {
		payload := enginePayload(1000+int(seq), 384)
		if _, err := crashWriter.AppendData(crashBatchID, seq, payload); err != nil {
			t.Fatal(err)
		}
	}
	if err := crashWriter.Close(); err != nil {
		t.Fatal(err)
	}

	repairResult, err := recovery.Repair(context.Background(), recovery.DefaultConfig(path))
	if err != nil {
		t.Fatalf("repair restart half batch: %v", err)
	}
	if len(repairResult.RepairedBatches) != 1 || repairResult.RepairedBatches[0].BatchID != crashBatchID {
		t.Fatalf("unexpected repair result: %+v", repairResult.RepairedBatches)
	}
	if _, err := recovery.Verify(context.Background(), path, nil); err != nil {
		t.Fatalf("verify after restart repair: %v", err)
	}
}
