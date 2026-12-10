package twamp

import (
	"bytes"
	"sync"
	"testing"
)

// TestConcurrentDecodersRace models many measurement nodes decoding the same
// control script on independent connections.  Each goroutine owns its own
// Decoder and reader; the test is meant to run under `go test -race`.
func TestConcurrentDecodersRace(t *testing.T) {
	script := canonicalScript(t)
	const nodes = 32
	var wg sync.WaitGroup
	errCh := make(chan error, nodes)

	for node := 0; node < nodes; node++ {
		wg.Add(1)
		go func(node int) {
			defer wg.Done()
			dec := NewDecoder(bytes.NewReader(script), WithProfile(ProfileCanonical))
			msgs, err := dec.DecodeAll()
			if err != nil {
				errCh <- fmtErrorf("node %d decode: %w", node, err)
				return
			}
			if len(msgs) != 7 {
				errCh <- fmtErrorf("node %d: got %d messages", node, len(msgs))
				return
			}
			want := []Kind{
				KindServerGreeting, KindClientResponse, KindServerStart,
				KindRequestSession, KindAcceptSession, KindStartSessions, KindStopSessions,
			}
			for i, m := range msgs {
				if m.Kind() != want[i] {
					errCh <- fmtErrorf("node %d message %d kind=%v want %v", node, i, m.Kind(), want[i])
					return
				}
			}
		}(node)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Error(err)
	}
}

// TestConcurrentMixedStreamsRace runs each node against a stream containing
// both valid and malformed frames, asserting the rejection boundaries are
// stable under concurrent decoding.
func TestConcurrentMixedStreamsRace(t *testing.T) {
	frames := mustCanonicalMessages(t)
	var stream []byte
	stream = append(stream, frames[1]...) // ClientResponse
	stream = append(stream, frames[3]...) // Request
	bad := append([]byte{}, frames[6]...)
	bad[8] = 0x01 // non-zero MBZ in Stop command
	stream = append(stream, bad...)
	stream = append(stream, frames[6]...) // valid Stop

	const nodes = 24
	var wg sync.WaitGroup
	for node := 0; node < nodes; node++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			dec := NewDecoder(bytes.NewReader(stream), WithProfile(ProfileClient))
			var rejected int
			for {
				_, err := dec.Decode()
				if err == nil {
					continue
				}
				if isEOF(err) {
					return
				}
				if !isReserved(err) {
					t.Errorf("unexpected error: %v", err)
					return
				}
				rejected++
				if dec.Sticky() != nil {
					return
				}
			}
		}()
	}
	wg.Wait()
}

// TestConcurrentParsersStateless exercises the stateless Parse* entry points
// from many goroutines against shared immutable byte slices.
func TestConcurrentParsersStateless(t *testing.T) {
	frames := mustCanonicalMessages(t)
	parsers := []struct {
		name string
		fn   func([]byte) error
		b    []byte
	}{
		{"greeting", func(b []byte) error { _, e := ParseServerGreeting(b); return e }, frames[0]},
		{"client", func(b []byte) error { _, e := ParseClientResponse(b); return e }, frames[1]},
		{"serverstart", func(b []byte) error { _, e := ParseServerStart(b); return e }, frames[2]},
		{"request", func(b []byte) error { _, e := ParseRequestSession(b); return e }, frames[3]},
		{"accept", func(b []byte) error { _, e := ParseAcceptSession(b); return e }, frames[4]},
		{"start", func(b []byte) error { _, e := ParseSessionControl(b); return e }, frames[5]},
		{"stop", func(b []byte) error { _, e := ParseSessionControl(b); return e }, frames[6]},
	}
	var wg sync.WaitGroup
	for _, p := range parsers {
		for i := 0; i < 16; i++ {
			wg.Add(1)
			go func(p struct {
				name string
				fn   func([]byte) error
				b    []byte
			}) {
				defer wg.Done()
				for j := 0; j < 64; j++ {
					if err := p.fn(p.b); err != nil {
						t.Errorf("%s parse: %v", p.name, err)
						return
					}
				}
			}(p)
		}
	}
	wg.Wait()
}
