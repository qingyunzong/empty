package checkpipe_test

import (
	"context"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-da32f4c3eb/checkpipe"
)

func TestHighPressurePipelineThroughput(t *testing.T) {
	const producers = 8
	const perProducer = 15000
	const total = producers * perProducer
	const payloadSize = 256
	const minimumSubmitRate = 20_000.0

	pipeline := checkpipe.New(checkpipe.Config{
		Capacity: 8192,
		Workers:  8,
	})
	defer func() { _ = pipeline.Close(context.Background()) }()

	ctx, cancel := context.WithTimeout(context.Background(), 120*time.Second)
	defer cancel()

	futures := make([]*checkpipe.Future, total)
	var nextID atomic.Uint64
	var submitFailures atomic.Int64
	var wg sync.WaitGroup

	submitStart := time.Now()
	wg.Add(producers)
	for producer := 0; producer < producers; producer++ {
		go func() {
			defer wg.Done()
			for index := 0; index < perProducer; index++ {
				id := int(nextID.Add(1) - 1)
				payload := deterministicPayload(id, payloadSize)
				future, err := pipeline.Submit(ctx, checkpipe.Request{
					BatchID: uint64(id / 64),
					Seq:     uint64(id),
					Payload: payload,
				})
				if err != nil {
					submitFailures.Add(1)
					t.Errorf("submit %d: %v", id, err)
					return
				}
				futures[id] = future
			}
		}()
	}
	wg.Wait()
	submitElapsed := time.Since(submitStart)

	if submitFailures.Load() != 0 {
		t.Fatalf("submit failures: %d", submitFailures.Load())
	}

	submitRate := float64(total) / submitElapsed.Seconds()
	verifyStart := time.Now()
	var waitFailures atomic.Int64
	var checksumMismatches atomic.Int64
	var checkerErrors atomic.Int64

	for id, future := range futures {
		result, err := future.Wait(ctx)
		if err != nil {
			waitFailures.Add(1)
			t.Errorf("wait %d: %v", id, err)
			continue
		}
		if result.Err != nil {
			checkerErrors.Add(1)
			t.Errorf("checker %d: %v", id, result.Err)
			continue
		}
		want := checkpipe.DefaultChecksum(deterministicPayload(id, payloadSize))
		if result.Checksum != want {
			checksumMismatches.Add(1)
			t.Errorf("checksum %d = %#x, want %#x", id, result.Checksum, want)
		}
	}
	verifyElapsed := time.Since(verifyStart)

	t.Logf("pipeline pressure: jobs=%d payload=%dB submit_rate=%.0f jobs/s submit_ms=%d verify_rate=%.0f jobs/s",
		total, payloadSize, submitRate, submitElapsed.Milliseconds(), float64(total)/verifyElapsed.Seconds())

	if waitFailures.Load() != 0 || checkerErrors.Load() != 0 || checksumMismatches.Load() != 0 {
		t.Fatalf("pipeline anomalies: wait=%d checker=%d mismatch=%d",
			waitFailures.Load(), checkerErrors.Load(), checksumMismatches.Load())
	}
	if submitRate < minimumSubmitRate {
		t.Fatalf("steady submit throughput %.0f jobs/s below target %.0f jobs/s", submitRate, minimumSubmitRate)
	}
}
