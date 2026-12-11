package adsb

import (
	"sync"
	"testing"
)

func TestConcurrentStreamDecoders(t *testing.T) {
	stream := buildChunkEquivalenceStream(t)
	var wg sync.WaitGroup
	for goroutine := 0; goroutine < 16; goroutine++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			decoder := NewStreamDecoder()
			var results []Result
			for _, value := range stream {
				if result, ok := decoder.FeedByte(value); ok {
					results = append(results, result)
				}
			}
			results = append(results, decoder.Finish()...)
			if len(results) != 11 {
				t.Errorf("concurrent stream event count = %d, want 11", len(results))
			}
			if decoder.Buffered() != 0 {
				t.Errorf("decoder retained %d bytes after Finish", decoder.Buffered())
			}
		}()
	}
	wg.Wait()
}
