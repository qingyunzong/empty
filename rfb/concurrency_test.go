package rfb

import (
	"sync"
	"testing"
)

// TestConcurrentFeed runs many goroutines against one decoder and one
// encoder. Run with -race to prove the internal mutex makes this safe.
func TestConcurrentFeed(t *testing.T) {
	cfg := testConfig()
	dec, err := NewDecoder(cfg)
	if err != nil {
		t.Fatal(err)
	}
	enc, err := NewEncoder(cfg)
	if err != nil {
		t.Fatal(err)
	}
	msg := buildRawMessage()

	var wg sync.WaitGroup
	for g := 0; g < 16; g++ {
		wg.Add(1)
		go func(seed int) {
			defer wg.Done()
			local, lerr := NewDecoder(cfg)
			if lerr != nil {
				t.Error(lerr)
				return
			}
			for i := 0; i < 50; i++ {
				// Shared decoder: only lifecycle calls, which must race-free.
				_ = dec.Buffered()
				if _, perr := enc.AppendFramebufferUpdate(nil, []RectInput{
					{X: 0, Y: 0, Width: 1, Height: 1, Encoding: EncRaw, RawPixels: pixel(1, 4)},
				}); perr != nil {
					t.Error(perr)
					return
				}
				// Local decoder: full parse of a fragmented stream.
				cut := (seed + i) % len(msg)
				if cut == 0 {
					cut = 1
				}
				if _, ferr := local.Feed(msg[:cut]); ferr != nil {
					t.Error(ferr)
					return
				}
				if _, ferr := local.Feed(msg[cut:]); ferr != nil {
					t.Error(ferr)
					return
				}
				if eerr := local.End(); eerr != nil {
					t.Error(eerr)
					return
				}
				local.Reset()
			}
		}(g)
	}

	// Hammer the shared decoder concurrently with resets and tiny feeds. The
	// stream may poison, but it must never data-race or panic.
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < 100; i++ {
				if g%2 == 0 {
					dec.Reset()
				} else {
					_, _ = dec.Feed(msg[:1])
					_ = dec.Buffered()
				}
			}
		}(g)
	}
	wg.Wait()
}

func TestNoPanicOnRandomInputs(t *testing.T) {
	cfg := testConfig()
	streams := [][]byte{
		buildRawMessage(),
		buildCopyRectMessage(),
		buildRREMessage(),
		buildHextileMessage(),
		buildZRLEMessage(t),
		buildColourMapMessage(),
	}
	for s := 0; s < 200; s++ {
		dec, _ := NewDecoder(cfg)
		var data []byte
		// Mutate a valid stream at random positions, then feed byte-wise.
		base := append([]byte(nil), streams[s%len(streams)]...)
		for m := 0; m <= s%4; m++ {
			if len(base) == 0 {
				continue
			}
			pos := (s*7 + m*13) % len(base)
			base[pos] = byte(s*m + pos)
		}
		data = base
		func() {
			defer func() {
				if r := recover(); r != nil {
					t.Fatalf("panic on mutated stream %d: %v", s, r)
				}
			}()
			for i := range data {
				_, _ = dec.Feed(data[i : i+1])
				if dec.hardErr != nil {
					break
				}
			}
			_ = dec.End()
		}()
	}
}
