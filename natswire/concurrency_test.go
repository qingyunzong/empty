package natswire

import (
	"fmt"
	"math/rand"
	"sync"
	"testing"
)

// TestConcurrentConnections runs many independent decoders in parallel and
// cross-checks every chunking strategy against the whole-block result.
// Run under -race to verify the per-connection state stays isolated.
func TestConcurrentConnections(t *testing.T) {
	const connections = 64
	streams := make([][]byte, connections)
	for i := range streams {
		streams[i] = buildMixedStream(t, 120)
	}

	baseSigs := make([][][]byte, connections)
	for i, stream := range streams {
		frames, perr := collect(DefaultConfig(), [][]byte{stream})
		if perr != nil {
			t.Fatalf("base stream %d: %v", i, perr)
		}
		baseSigs[i] = frameSignature(t, frames)
	}

	var wg sync.WaitGroup
	errCh := make(chan error, connections)
	for i := 0; i < connections; i++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(id) + 99))
			stream := streams[id]

			// Each connection cycles through whole, random and byte-wise
			// chunking using its own Decoder instances.
			for round := 0; round < 3; round++ {
				dec := newDecoder(DefaultConfig())
				var got [][]byte
				emit := func(m *Message) {
					wire, err := Encode(m.Clone())
					if err != nil {
						errCh <- err
						return
					}
					got = append(got, wire)
				}

				switch round {
				case 0:
					if err := dec.Feed(stream, emit); err != nil {
						errCh <- err
						return
					}
				case 1:
					for pos := 0; pos < len(stream); {
						step := rng.Intn(23) + 1
						end := pos + step
						if end > len(stream) {
							end = len(stream)
						}
						if err := dec.Feed(stream[pos:end], emit); err != nil {
							errCh <- err
							return
						}
						pos = end
					}
				case 2:
					for _, b := range stream {
						if err := dec.Feed([]byte{b}, emit); err != nil {
							errCh <- err
							return
						}
					}
				}

				if !sameSignature(got, baseSigs[id]) {
					errCh <- errMismatch(id, round)
					return
				}
			}
		}(i)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Error(err)
	}
}

func errMismatch(id, round int) error {
	return fmt.Errorf("connection %d round %d produced a divergent frame sequence", id, round)
}
