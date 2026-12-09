package mvccwatermark

import (
	"math/rand"
	"runtime"
	"sync"
	"testing"
	"time"
)

func TestRegistryEmptyWatermark(t *testing.T) {
	registry := NewRegistry()
	if got := registry.Watermark(); got != NoWatermark {
		t.Fatalf("empty watermark = %d, want %d", got, NoWatermark)
	}
	if registry.ActiveCount() != 0 {
		t.Fatalf("active count = %d, want 0", registry.ActiveCount())
	}
}

func TestRegistryOrderedWatermarkAndSegmentRollover(t *testing.T) {
	registry := NewRegistry()
	total := segmentSize + 16
	snapshots := make([]*Snapshot, total)

	for i := range snapshots {
		snapshot := registry.Begin()
		if want := Seq(i + 1); snapshot.Seq() != want {
			t.Fatalf("snapshot %d seq = %d, want %d", i, snapshot.Seq(), want)
		}
		snapshots[i] = snapshot
	}

	if got := registry.Watermark(); got != snapshots[0].Seq() {
		t.Fatalf("watermark = %d, want oldest %d", got, snapshots[0].Seq())
	}

	for i := 0; i < segmentSize; i++ {
		snapshots[i].Release()
	}
	if got := registry.Watermark(); got != snapshots[segmentSize].Seq() {
		t.Fatalf("after first segment release watermark = %d, want %d",
			got, snapshots[segmentSize].Seq())
	}

	for _, snapshot := range snapshots[segmentSize:] {
		snapshot.Release()
	}
	if got := registry.Watermark(); got != NoWatermark {
		t.Fatalf("after all release watermark = %d, want %d", got, NoWatermark)
	}
	if registry.ActiveCount() != 0 {
		t.Fatalf("active count = %d, want 0", registry.ActiveCount())
	}
}

func TestRegistryLongSnapshotProtectsAllShortViews(t *testing.T) {
	registry := NewRegistry()
	long := registry.Begin()
	defer long.Release()

	for i := 0; i < 256; i++ {
		short := registry.Begin()
		if got := registry.Watermark(); got != long.Seq() {
			t.Fatalf("iteration %d watermark = %d, want long seq %d", i, got, long.Seq())
		}
		short.Release()
	}

	if got := registry.Watermark(); got != long.Seq() {
		t.Fatalf("long-view watermark = %d, want %d", got, long.Seq())
	}
	long.Release()
	if got := registry.Watermark(); got != NoWatermark {
		t.Fatalf("after long release watermark = %d, want %d", got, NoWatermark)
	}
}

func TestRegistryConcurrentChurnUnderRace(t *testing.T) {
	registry := NewRegistry()
	stop := make(chan struct{})
	var workers sync.WaitGroup

	for workerID := 0; workerID < 8; workerID++ {
		workers.Add(1)
		go func(id int) {
			defer workers.Done()
			rng := rand.New(rand.NewSource(int64(id + 1)))
			for {
				select {
				case <-stop:
					return
				default:
				}
				snapshot := registry.Begin()
				if rng.Intn(2) == 0 {
					runtime.Gosched()
				}
				snapshot.Release()
			}
		}(workerID)
	}

	var scanner sync.WaitGroup
	scanner.Add(1)
	go func() {
		defer scanner.Done()
		for {
			select {
			case <-stop:
				return
			default:
			}
			_ = registry.Watermark()
			runtime.Gosched()
		}
	}()

	time.Sleep(250 * time.Millisecond)
	close(stop)
	workers.Wait()
	scanner.Wait()

	if registry.ActiveCount() != 0 {
		t.Fatalf("active count = %d, want zero after churn", registry.ActiveCount())
	}
	if got := registry.Watermark(); got != NoWatermark {
		t.Fatalf("final watermark = %d, want %d", got, NoWatermark)
	}
}

func TestRegistryConcurrentReleaseOrder(t *testing.T) {
	registry := NewRegistry()
	const count = 512
	snapshots := make([]*Snapshot, count)
	for i := range snapshots {
		snapshots[i] = registry.Begin()
	}

	var wg sync.WaitGroup
	for _, snapshot := range snapshots {
		wg.Add(1)
		go func(snapshot *Snapshot) {
			defer wg.Done()
			snapshot.Release()
		}(snapshot)
	}
	wg.Wait()

	if registry.ActiveCount() != 0 {
		t.Fatalf("active count = %d, want 0", registry.ActiveCount())
	}
	if got := registry.Watermark(); got != NoWatermark {
		t.Fatalf("watermark = %d, want %d", got, NoWatermark)
	}

	if snapshot := snapshots[0]; !snapshot.Released() {
		t.Fatal("first snapshot reports not released")
	}
	snapshots[0].Release()
	if registry.ActiveCount() != 0 {
		t.Fatalf("idempotent release changed count to %d", registry.ActiveCount())
	}
}
