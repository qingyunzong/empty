package checkpipe_test

import (
	"context"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-da32f4c3eb/checkpipe"
)

func TestChannelConcurrentMPMC(t *testing.T) {
	channel := checkpipe.NewChannel[int](1024)
	const producers = 8
	const perProducer = 5000
	const consumers = 4
	const total = producers * perProducer

	var (
		sendWG    sync.WaitGroup
		recvWG    sync.WaitGroup
		mu        sync.Mutex
		seen      = make(map[int]int, total)
		sendError atomicError
		recvError atomicError
	)

	recvWG.Add(consumers)
	for consumer := 0; consumer < consumers; consumer++ {
		go func() {
			defer recvWG.Done()
			for {
				value, err := channel.Recv(context.Background())
				if err != nil {
					if err != checkpipe.ErrClosed {
						recvError.Store(err)
					}
					return
				}
				mu.Lock()
				seen[value]++
				mu.Unlock()
			}
		}()
	}

	sendWG.Add(producers)
	for producer := 0; producer < producers; producer++ {
		base := producer * perProducer
		go func(base int) {
			defer sendWG.Done()
			for index := 0; index < perProducer; index++ {
				ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
				err := channel.Send(ctx, base+index)
				cancel()
				if err != nil {
					sendError.Store(err)
					return
				}
			}
		}(base)
	}

	sendWG.Wait()
	if sendError.Load() != nil {
		t.Fatalf("send failed: %v", sendError.Load())
	}
	if err := channel.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	recvWG.Wait()
	if recvError.Load() != nil {
		t.Fatalf("receive failed: %v", recvError.Load())
	}
	if len(seen) != total {
		t.Fatalf("unique values = %d, want %d", len(seen), total)
	}
	for value, count := range seen {
		if count != 1 {
			t.Fatalf("value %d delivered %d times", value, count)
		}
	}
}

type atomicError struct {
	err error
	mu  sync.Mutex
}

func (a *atomicError) Store(err error) {
	a.mu.Lock()
	a.err = err
	a.mu.Unlock()
}

func (a *atomicError) Load() error {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.err
}
