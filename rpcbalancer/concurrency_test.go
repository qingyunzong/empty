package rpcbalancer_test

import (
	"context"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"prescreen.local/ps-b2f4cb535b/rpcbalancer"
)

func TestConcurrentPicksAndAtomicPickerSwaps(t *testing.T) {
	dialer := newFakeDialer()
	dialer.autoServe = true
	client := newRoundRobinClient(t, []rpcbalancer.Address{"a", "b"}, dialer)
	waitClientState(t, client, rpcbalancer.Ready)

	var pickCount atomic.Int64
	var errorCount atomic.Int64
	var firstErrorMu sync.Mutex
	var firstError error
	stop := make(chan struct{})
	var workers sync.WaitGroup

	for worker := 0; worker < 8; worker++ {
		workers.Add(1)
		go func() {
			defer workers.Done()
			for {
				select {
				case <-stop:
					return
				default:
				}

				ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
				result, err := client.Pick(ctx)
				cancel()
				if err != nil {
					errorCount.Add(1)
					firstErrorMu.Lock()
					if firstError == nil {
						firstError = err
					}
					firstErrorMu.Unlock()
					continue
				}
				pickCount.Add(1)
				result.Release()
			}
		}()
	}

	sets := [][]rpcbalancer.Address{
		{"a", "b", "c"},
		{"a", "b", "d"},
		{"a", "b", "c", "d"},
		{"a", "b"},
	}
	for iteration := 0; iteration < 80; iteration++ {
		addresses := sets[iteration%len(sets)]
		if err := client.UpdateAddresses(addresses); err != nil {
			t.Fatalf("concurrent UpdateAddresses #%d error = %v", iteration, err)
		}
		time.Sleep(2 * time.Millisecond)
	}

	close(stop)
	workers.Wait()

	if errorCount.Load() != 0 {
		firstErrorMu.Lock()
		err := firstError
		firstErrorMu.Unlock()
		t.Fatalf("concurrent Picks produced %d errors; first=%v", errorCount.Load(), err)
	}
	if pickCount.Load() == 0 {
		t.Fatal("no concurrent Picks succeeded")
	}
	if dialer.CallCount("a") != 1 || dialer.CallCount("b") != 1 {
		t.Fatalf("core connections redialed: a=%d b=%d", dialer.CallCount("a"), dialer.CallCount("b"))
	}
}
