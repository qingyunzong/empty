package walbacklog_test

import (
	"context"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-da32f4c3eb/walbacklog"
)

func peakConfig() walbacklog.Config {
	return walbacklog.Config{
		InitialRate:   1000,
		MinRate:       10,
		MaxRate:       1000,
		Burst:         100,
		TargetBacklog: 100,
		LowBacklog:    10,
		HardBacklog:   1000,
		IncreaseRate:  100,
	}
}

func TestControllerPeakShavingAIMD(t *testing.T) {
	controller, err := walbacklog.New(peakConfig())
	if err != nil {
		t.Fatal(err)
	}

	controller.AddBacklog(500)
	snapshot := controller.Reconcile()
	if snapshot.Rate != 200 {
		t.Fatalf("high backlog rate = %v, want 200", snapshot.Rate)
	}

	controller.AddBacklog(500)
	snapshot = controller.Reconcile()
	if snapshot.Rate != 10 {
		t.Fatalf("hard backlog rate = %v, want min 10", snapshot.Rate)
	}

	controller.ReleaseBacklog(1000)
	if controller.Backlog() != 0 {
		t.Fatalf("backlog = %d, want 0", controller.Backlog())
	}
	for expected := 110.0; expected <= 1000; expected += 100 {
		snapshot = controller.Reconcile()
		if snapshot.Rate != expected {
			t.Fatalf("recovery rate = %v, want %v", snapshot.Rate, expected)
		}
	}

	controller.ReleaseBacklog(100)
	if controller.Backlog() != 0 {
		t.Fatalf("release clamp backlog = %d, want 0", controller.Backlog())
	}
}

func TestControllerTokenBucketAdmission(t *testing.T) {
	config := peakConfig()
	config.MinRate = 1
	config.InitialRate = 1
	config.MaxRate = 1000
	config.Burst = 1
	controller, err := walbacklog.New(config)
	if err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	if err := controller.Acquire(ctx, 1); err != nil {
		t.Fatalf("burst acquire: %v", err)
	}

	start := time.Now()
	if err := controller.Acquire(ctx, 1); err != nil {
		t.Fatalf("refill acquire: %v", err)
	}
	if elapsed := time.Since(start); elapsed < 700*time.Millisecond || elapsed > 3*time.Second {
		t.Fatalf("token refill waited %v, want approximately 1s at 1000/s", elapsed)
	}

	stats := controller.Stats()
	if stats.AdmittedRequests != 2 {
		t.Fatalf("admitted = %d, want 2", stats.AdmittedRequests)
	}
}

func TestControllerConcurrentAcquire(t *testing.T) {
	config := walbacklog.DefaultConfig()
	config.InitialRate = 2_000_000
	config.MinRate = 100_000
	config.MaxRate = 4_000_000
	config.Burst = 100_000
	controller, err := walbacklog.New(config)
	if err != nil {
		t.Fatal(err)
	}

	const producers = 16
	const perProducer = 5000
	var wg sync.WaitGroup
	var failures atomic.Int64
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()

	wg.Add(producers)
	for producer := 0; producer < producers; producer++ {
		go func() {
			defer wg.Done()
			for index := 0; index < perProducer; index++ {
				if err := controller.Acquire(ctx, 1); err != nil {
					failures.Add(1)
					t.Errorf("acquire: %v", err)
					return
				}
			}
		}()
	}
	wg.Wait()

	if failures.Load() != 0 {
		t.Fatalf("acquire failures: %d", failures.Load())
	}
	stats := controller.Stats()
	if stats.AdmittedRequests != producers*perProducer {
		t.Fatalf("admitted = %d, want %d", stats.AdmittedRequests, producers*perProducer)
	}
}

func TestControllerAcquireContextCancel(t *testing.T) {
	config := peakConfig()
	config.InitialRate = 1
	config.MinRate = 1
	config.MaxRate = 1
	config.Burst = 0
	controller, err := walbacklog.New(config)
	if err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	go func() {
		time.Sleep(50 * time.Millisecond)
		cancel()
	}()

	err = controller.Acquire(ctx, 1)
	if err != context.Canceled {
		t.Fatalf("Acquire error = %v, want context.Canceled", err)
	}
}

func TestControllerHighPressureBacklogLoop(t *testing.T) {
	config := walbacklog.Config{
		InitialRate:   10_000_000,
		MinRate:       100_000,
		MaxRate:       100_000_000,
		Burst:         1_000_000,
		TargetBacklog: 10_000_000,
		LowBacklog:    1_000_000,
		HardBacklog:   100_000_000,
		IncreaseRate:  1_000_000,
	}
	controller, err := walbacklog.New(config)
	if err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go controller.Run(ctx, time.Millisecond)

	const writers = 8
	const iterations = 20000
	var wg sync.WaitGroup
	var failures atomic.Int64
	wg.Add(writers)
	for writer := 0; writer < writers; writer++ {
		go func() {
			defer wg.Done()
			for index := 0; index < iterations; index++ {
				if err := controller.Acquire(context.Background(), 1); err != nil {
					failures.Add(1)
					t.Errorf("acquire: %v", err)
					return
				}
				controller.AddBacklog(1)
				if index%2 == 0 {
					controller.ReleaseBacklog(1)
				}
				if index%3 == 0 {
					controller.Reconcile()
				}
			}
		}()
	}
	wg.Wait()
	if failures.Load() != 0 {
		t.Fatalf("failures: %d", failures.Load())
	}
	stats := controller.Stats()
	if stats.AdmittedRequests != writers*iterations {
		t.Fatalf("admitted requests = %d, want %d", stats.AdmittedRequests, writers*iterations)
	}
}

func TestControllerOversizedWeightDoesNotStall(t *testing.T) {
	config := peakConfig()
	config.MinRate = 10
	config.InitialRate = 1000
	config.MaxRate = 1000
	config.Burst = 1
	controller, err := walbacklog.New(config)
	if err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	if err := controller.Acquire(ctx, 5); err != nil {
		t.Fatalf("oversized acquire: %v", err)
	}
	start := time.Now()
	if err := controller.Acquire(ctx, 1); err != nil {
		t.Fatalf("debt replenishment acquire: %v", err)
	}
	if elapsed := time.Since(start); elapsed > 2*time.Second {
		t.Fatalf("oversized debt acquisition stalled for %v", elapsed)
	}

	stats := controller.Stats()
	if stats.AdmittedRequests != 2 || stats.AdmittedWeight != 6 {
		t.Fatalf("admission stats = requests %d weight %d, want 2/6", stats.AdmittedRequests, stats.AdmittedWeight)
	}
}
