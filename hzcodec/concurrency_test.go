package hzcodec

import (
	"bytes"
	"errors"
	"math/rand"
	"sync"
	"testing"
)

// TestConcurrentDecoders models many connections, each owning a Decoder and
// being driven concurrently. Run with -race to verify the design (one decoder
// per connection goroutine, shared immutable input and encoder) is race free.
func TestConcurrentDecoders(t *testing.T) {
	_, stream := corpus(t)
	splits := [][][]byte{
		splitWhole(stream),
		splitByte(stream),
		splitRandom(stream, rand.New(rand.NewSource(11))),
		splitRandom(stream, rand.New(rand.NewSource(22))),
	}

	const workers = 32
	var wg sync.WaitGroup
	errCh := make(chan error, workers)
	wg.Add(workers)
	for w := 0; w < workers; w++ {
		w := w
		go func() {
			defer wg.Done()
			d := mustDecoder(t)
			chunks := splits[w%len(splits)]
			msgs, n, err := feedAll(d, chunks)
			if err != nil {
				errCh <- err
				return
			}
			if n != len(stream) {
				errCh <- errors.New("consumed byte mismatch")
				return
			}
			if err := d.Close(); err != nil {
				errCh <- err
				return
			}
			// Every connection must decode the same messages.
			ref := runOne(t, splitWhole(stream))
			if len(msgs) != ref.messages {
				errCh <- errors.New("message count mismatch")
				return
			}
			for _, m := range msgs {
				wire, err := EncodeMessage(m)
				if err != nil {
					errCh <- err
					return
				}
				// Re-encoded wire must itself decode identically.
				d2 := mustDecoder(t)
				back, _, err := d2.Write(wire)
				if err != nil || len(back) != 1 {
					errCh <- errors.New("re-encode round trip failed")
					return
				}
				assertMessageEqual(t, back[0], m)
			}
		}()
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}
}

// TestConcurrentStreamEncoder hammers a single shared StreamEncoder, which is
// documented as safe for concurrent use.
func TestConcurrentStreamEncoder(t *testing.T) {
	var buf threadSafeBuffer
	enc, err := NewStreamEncoder(&buf)
	if err != nil {
		t.Fatal(err)
	}
	m := Message{NewFrame(FlagUnfragmented|FlagFinal, []byte("shared-encoder"))}

	const workers = 16
	var wg sync.WaitGroup
	wg.Add(workers)
	for i := 0; i < workers; i++ {
		go func() {
			defer wg.Done()
			for j := 0; j < 200; j++ {
				if err := enc.WriteMessage(m); err != nil {
					t.Error(err)
					return
				}
			}
		}()
	}
	wg.Wait()

	d := mustDecoder(t)
	got, n, err := d.Write(buf.bytes())
	if err != nil {
		t.Fatal(err)
	}
	if want := workers * 200; len(got) != want {
		t.Fatalf("decoded %d messages want %d", len(got), want)
	}
	if n != buf.Len() {
		t.Fatalf("consumed %d of %d", n, buf.Len())
	}
}

type threadSafeBuffer struct {
	mu  sync.Mutex
	buf bytes.Buffer
}

func (b *threadSafeBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

func (b *threadSafeBuffer) Len() int {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Len()
}

func (b *threadSafeBuffer) bytes() []byte {
	b.mu.Lock()
	defer b.mu.Unlock()
	out := make([]byte, b.buf.Len())
	copy(out, b.buf.Bytes())
	return out
}
