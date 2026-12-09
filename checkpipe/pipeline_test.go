package checkpipe_test

import (
	"context"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-da32f4c3eb/checkpipe"
)

func TestPipelineChecksumAndResultHandler(t *testing.T) {
	var (
		mu      sync.Mutex
		handled = make(map[uint64]uint64)
	)
	pipeline := checkpipe.New(checkpipe.Config{
		Capacity: 256,
		Workers:  4,
		ResultHandler: func(result checkpipe.Result) {
			if result.Err != nil {
				t.Errorf("unexpected checker error: %v", result.Err)
			}
			mu.Lock()
			handled[result.Seq] = result.Checksum
			mu.Unlock()
		},
	})
	t.Cleanup(func() { _ = pipeline.Close(context.Background()) })

	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()

	const count = 2000
	futures := make([]*checkpipe.Future, count)
	for id := 0; id < count; id++ {
		size := 128 + (id % 512)
		future, err := pipeline.Submit(ctx, checkpipe.Request{
			BatchID: uint64(id / 16),
			Seq:     uint64(id),
			Payload: deterministicPayload(id, size),
		})
		if err != nil {
			t.Fatalf("submit %d: %v", id, err)
		}
		futures[id] = future
	}

	for id, future := range futures {
		result, err := future.Wait(ctx)
		if err != nil {
			t.Fatalf("wait %d: %v", id, err)
		}
		size := 128 + (id % 512)
		want := checkpipe.DefaultChecksum(deterministicPayload(id, size))
		if result.Checksum != want {
			t.Fatalf("checksum %d = %#x, want %#x", id, result.Checksum, want)
		}
	}

	if err := pipeline.Close(ctx); err != nil {
		t.Fatalf("close pipeline: %v", err)
	}

	mu.Lock()
	defer mu.Unlock()
	if len(handled) != count {
		t.Fatalf("handler results = %d, want %d", len(handled), count)
	}
}

func TestPipelineCloseDrainsQueuedJobs(t *testing.T) {
	started := make(chan struct{}, 128)
	release := make(chan struct{})
	pipeline := checkpipe.New(checkpipe.Config{
		Capacity: 128,
		Workers:  2,
		ResultHandler: func(checkpipe.Result) {
			started <- struct{}{}
			<-release
		},
	})
	t.Cleanup(func() { _ = pipeline.Close(context.Background()) })

	const count = 100
	for id := 0; id < count; id++ {
		_, err := pipeline.Submit(context.Background(), checkpipe.Request{
			BatchID: 1,
			Seq:     uint64(id),
			Payload: deterministicPayload(id, 32),
		})
		if err != nil {
			t.Fatalf("submit %d: %v", id, err)
		}
	}

	deadline := time.Now().Add(2 * time.Second)
	for len(started) < 2 && time.Now().Before(deadline) {
		time.Sleep(time.Millisecond)
	}
	if len(started) < 2 {
		t.Fatalf("workers did not start: started=%d", len(started))
	}

	closed := make(chan error, 1)
	go func() {
		closed <- pipeline.Close(context.Background())
	}()

	select {
	case err := <-closed:
		t.Fatalf("Close returned before release: %v", err)
	case <-time.After(20 * time.Millisecond):
	}

	close(release)
	select {
	case err := <-closed:
		if err != nil {
			t.Fatalf("close: %v", err)
		}
	case <-time.After(10 * time.Second):
		t.Fatal("pipeline Close did not drain queued jobs")
	}
}
