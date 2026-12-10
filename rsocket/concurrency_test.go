package rsocket

import (
	"sync"
	"testing"
)

func TestDecoderConcurrentConnections(t *testing.T) {
	wire := sampleWire(t)
	expectedFrames := len(sampleFrames())

	const connections = 32
	var wg sync.WaitGroup
	errCh := make(chan error, connections)

	for connection := 0; connection < connections; connection++ {
		wg.Add(1)
		go func(seed int) {
			defer wg.Done()
			decoder := NewDecoder(DefaultConfig())
			chunks := randomChunks(wire, int64(seed)*7919+17, 31)
			count := 0
			for _, chunk := range chunks {
				frames, err := decoder.Feed(chunk)
				if err != nil {
					errCh <- err
					return
				}
				count += len(frames)
			}
			if err := decoder.Finish(); err != nil {
				errCh <- err
				return
			}
			if count != expectedFrames {
				errCh <- &ProtocolError{Offset: -1, Reason: errCountMismatch(count, expectedFrames)}
			}
		}(connection)
	}

	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Errorf("concurrent connection decode failed: %v", err)
		}
	}
}

func TestReassemblerConcurrentStreams(t *testing.T) {
	const goroutines = 24
	var wg sync.WaitGroup
	errCh := make(chan error, goroutines)

	for group := 0; group < goroutines; group++ {
		wg.Add(1)
		go func(group int) {
			defer wg.Done()
			reassembler := NewReassembler(DefaultReassemblyConfig())
			streamID := uint32(group + 1)
			original := NewPayloadFrame(streamID, FlagNext|FlagComplete, nil,
				[]byte("concurrent-fragment-payload"))
			fragments, err := FragmentFrame(original, 24)
			if err != nil {
				errCh <- err
				return
			}
			var completed *Frame
			for _, fragment := range fragments {
				message, err := reassembler.Push(fragment)
				if err != nil {
					errCh <- err
					return
				}
				if message != nil {
					completed = message
				}
			}
			if completed == nil || string(completed.Data) != string(original.Data) {
				errCh <- errFragmentMismatch(group)
			}
		}(group)
	}

	wg.Wait()
	close(errCh)
	for err := range errCh {
		if err != nil {
			t.Error(err)
		}
	}
}
