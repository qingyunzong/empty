package ads

import (
	"bytes"
	"errors"
	"io"
	"math/rand"
	"sync"
	"testing"
)

func TestConcurrentDecoders(t *testing.T) {
	stream, want := buildMixedStream(t, 40)
	var wg sync.WaitGroup
	for g := 0; g < 24; g++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			r := &rngChunkReader{data: stream, rng: rand.New(rand.NewSource(seed))}
			d := NewDecoder(r)
			idx := 0
			for {
				f, err := d.Next()
				if errors.Is(err, io.EOF) {
					if idx != len(want) {
						t.Errorf("decoder %d: got %d frames, want %d", seed, idx, len(want))
					}
					return
				}
				if err != nil {
					t.Errorf("decoder %d: %v", seed, err)
					return
				}
				exp, err := want[idx].MarshalBinary()
				if err != nil {
					t.Error(err)
					return
				}
				got, err := f.MarshalBinary()
				if err != nil || !bytes.Equal(exp, got) {
					t.Errorf("decoder %d frame %d mismatch", seed, idx)
					return
				}
				idx++
			}
		}(int64(g) + 1)
	}
	wg.Wait()
}

func TestConcurrentEncoder(t *testing.T) {
	pr, pw := io.Pipe()
	enc := NewEncoder(pw)
	const writers = 8
	const perWriter = 50

	var wg sync.WaitGroup
	for g := 0; g < writers; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < perWriter; i++ {
				f := &Frame{
					TCPCommand: CmdAMSCommand,
					Target:     sampleTarget(),
					Source:     sampleSource(),
					InvokeID:   uint32(g*perWriter + i),
					Payload:    &ReadStateRequest{},
				}
				if err := enc.WriteFrame(f); err != nil {
					t.Error(err)
					return
				}
			}
		}(g)
	}

	done := make(chan struct{})
	go func() {
		wg.Wait()
		_ = pw.Close()
		close(done)
	}()

	d := NewDecoder(pr)
	count := 0
	for {
		_, err := d.Next()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		count++
	}
	<-done
	if count != writers*perWriter {
		t.Fatalf("encoded/decoded %d frames, want %d", count, writers*perWriter)
	}
}

func BenchmarkDecodeMixedStream(b *testing.B) {
	stream, frames := buildMixedStream(b, 200)
	b.SetBytes(int64(len(stream)) / int64(len(frames)))
	b.ReportAllocs()
	b.ResetTimer()
	totalFrames := 0
	for i := 0; i < b.N; i++ {
		d := NewDecoder(bytes.NewReader(stream))
		n := 0
		for {
			_, err := d.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				b.Fatal(err)
			}
			n++
		}
		if n != len(frames) {
			b.Fatalf("decoded %d, want %d", n, len(frames))
		}
		totalFrames += n
	}
	b.ReportMetric(float64(totalFrames)/b.Elapsed().Seconds(), "frames/s")
}

func BenchmarkRoundTripSmallFrames(b *testing.B) {
	f := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		InvokeID:   1,
		Payload:    &ReadRequest{IndexGroup: 1, IndexOffset: 2, Length: 4},
	}
	raw, err := f.MarshalBinary()
	if err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.SetBytes(int64(len(raw)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := UnmarshalFrame(raw); err != nil {
			b.Fatal(err)
		}
	}
}
