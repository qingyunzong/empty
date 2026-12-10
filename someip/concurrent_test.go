package someip

import (
	"bytes"
	"sync"
	"testing"
)

// TestConcurrentDecoders runs many independent decoders in parallel;
// run with -race to validate freedom from data races. Each goroutine
// decodes a distinct mixed stream and must produce results identical
// to a sequential reference decode.
func TestConcurrentDecoders(t *testing.T) {
	const workers = 16
	streams := make([][]byte, workers)
	want := make([][]Message, workers)
	for w := 0; w < workers; w++ {
		var stream []byte
		// Interleave plain messages and TP sessions unique per worker.
		for s := 0; s < 4; s++ {
			payload := bytes.Repeat([]byte{byte(w), byte(s)}, 100+s*40)
			m := tpMessage(payload)
			m.RequestID = uint32(w<<16 | s)
			frames, err := MarshalTP(m, 48)
			if err != nil {
				t.Fatalf("MarshalTP: %v", err)
			}
			for _, f := range frames {
				stream = append(stream, f...)
				n, _ := Marshal(notif(uint32(0x7000+w), []byte{byte(s)}))
				stream = append(stream, n...)
			}
		}
		streams[w] = stream
		ref := NewDecoder()
		msgs, err := ref.Feed(stream)
		if err != nil {
			t.Fatalf("reference decode %d: %v", w, err)
		}
		want[w] = msgs
	}

	var wg sync.WaitGroup
	errs := make(chan string, workers)
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			d := NewDecoder()
			var got []Message
			// Feed in odd-sized chunks to vary frame boundaries.
			for pos := 0; pos < len(streams[w]); {
				n := 13
				if rem := len(streams[w]) - pos; rem < n {
					n = rem
				}
				msgs, err := d.Feed(streams[w][pos : pos+n])
				if err != nil {
					errs <- err.Error()
					return
				}
				got = append(got, msgs...)
				pos += n
			}
			if len(got) != len(want[w]) {
				errs <- "message count mismatch"
				return
			}
			for i := range got {
				if got[i].MessageID != want[w][i].MessageID ||
					!bytes.Equal(got[i].Payload, want[w][i].Payload) {
					errs <- "message mismatch"
					return
				}
			}
		}(w)
	}
	wg.Wait()
	close(errs)
	for e := range errs {
		t.Fatal(e)
	}
}
