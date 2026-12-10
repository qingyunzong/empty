package sbe_test

import (
	"bytes"
	"fmt"
	"sync"
	"testing"

	"prescreen.local/ps-877bc5ccb7/sbe"
)

func TestConcurrentMarketCodecRace(t *testing.T) {
	frame := mustEncodeMarket(t, sampleMarketSnapshot())
	multiFrame := append(append([]byte(nil), frame...), frame...)

	const goroutines = 24
	const iterations = 128
	var wg sync.WaitGroup
	var failureMu sync.Mutex
	var failures []error

	for goroutineIndex := 0; goroutineIndex < goroutines; goroutineIndex++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			reader := bytes.NewReader(frame)
			streamDecoder := sbe.NewStreamDecoder(reader, sbe.MarketSchema)
			dst := make([]byte, 0, len(frame)*2)
			var decoded sbe.MarketSnapshot

			for iteration := 0; iteration < iterations; iteration++ {
				if err := sbe.DecodeMarketInto(frame, &decoded); err != nil {
					failureMu.Lock()
					failures = append(failures, fmt.Errorf("g=%d i=%d decode: %w", id, iteration, err))
					failureMu.Unlock()
					return
				}
				if decoded.Sequence != sampleMarketSnapshot().Sequence || decoded.BookCount != 2 {
					failureMu.Lock()
					failures = append(failures, fmt.Errorf("g=%d i=%d unexpected decode %+v", id, iteration, decoded))
					failureMu.Unlock()
					return
				}

				if _, err := sbe.VerifyFrame(frame, sbe.MarketSchema); err != nil {
					failureMu.Lock()
					failures = append(failures, fmt.Errorf("g=%d i=%d verify: %w", id, iteration, err))
					failureMu.Unlock()
					return
				}

				encoded, err := sbe.AppendMarket(dst[:0], &decoded)
				if err != nil {
					failureMu.Lock()
					failures = append(failures, fmt.Errorf("g=%d i=%d encode: %w", id, iteration, err))
					failureMu.Unlock()
					return
				}
				if !bytes.Equal(encoded, frame) {
					failureMu.Lock()
					failures = append(failures, fmt.Errorf("g=%d i=%d re-encode differs", id, iteration))
					failureMu.Unlock()
					return
				}
				dst = encoded

				frames, err := sbe.MarketSchema.Split(multiFrame)
				if err != nil || len(frames) != 2 {
					failureMu.Lock()
					failures = append(failures, fmt.Errorf("g=%d i=%d split count=%d err=%w", id, iteration, len(frames), err))
					failureMu.Unlock()
					return
				}

				reader.Reset(frame)
				info, err := streamDecoder.VerifyNext()
				if err != nil {
					failureMu.Lock()
					failures = append(failures, fmt.Errorf("g=%d i=%d stream: %w", id, iteration, err))
					failureMu.Unlock()
					return
				}
				if info.FrameBytes != int64(len(frame)) {
					failureMu.Lock()
					failures = append(failures, fmt.Errorf("g=%d i=%d stream length=%d", id, iteration, info.FrameBytes))
					failureMu.Unlock()
					return
				}
			}
		}(goroutineIndex)
	}

	wg.Wait()
	for _, err := range failures {
		t.Error(err)
	}
}
