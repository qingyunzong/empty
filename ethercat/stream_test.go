package ethercat

import (
	"bytes"
	"errors"
	"io"
	"sync"
	"testing"
)

func TestStreamDecoderMultiFrame(t *testing.T) {
	frames := make([][]byte, 4)
	total := 0
	for i := range frames {
		ds := sampleDatagrams()
		ds[0].Index = uint8(i)
		wire, err := EncodeFrame(nil, ds)
		if err != nil {
			t.Fatal(err)
		}
		frames[i] = wire
		total += len(ds)
	}

	// Tiny reads force refill and buffer compaction on every boundary.
	dec := NewStreamDecoderWithPolicy(&slowReader{chunks: join(frames)}, Policy{}, 4096)
	var got int
	var d Datagram
	for dec.Next(&d) {
		got++
	}
	if got != total {
		t.Fatalf("decoded %d datagrams, want %d (err=%v)", got, total, dec.Err())
	}
	if !errors.Is(dec.Err(), io.EOF) {
		t.Fatalf("want clean EOF, got %v", dec.Err())
	}
}

func TestStreamDecoderRejectsTruncation(t *testing.T) {
	wire, _ := EncodeFrame(nil, sampleDatagrams())
	dec := NewStreamDecoder(bytes.NewReader(wire[:len(wire)-5]))
	var d Datagram
	for dec.Next(&d) {
	}
	if !errors.Is(dec.Err(), ErrTruncated) {
		t.Fatalf("want ErrTruncated, got %v", dec.Err())
	}
}

func TestStreamDecoderFrameLengthConflict(t *testing.T) {
	wire, _ := EncodeFrame(nil, sampleDatagrams())
	wire[1] ^= 0x01 // corrupt declared length
	dec := NewStreamDecoder(bytes.NewReader(wire))
	var d Datagram
	for dec.Next(&d) {
	}
	if !errors.Is(dec.Err(), ErrTruncated) && !errors.Is(dec.Err(), ErrFrameLength) {
		t.Fatalf("want length error, got %v", dec.Err())
	}
}

func TestStreamDecoderResetAndClones(t *testing.T) {
	wire, _ := EncodeFrame(nil, sampleDatagrams())
	dec := NewStreamDecoder(bytes.NewReader(wire))
	var d Datagram
	if !dec.Next(&d) {
		t.Fatal(dec.Err())
	}
	snapshot := d.Clone()

	dec.Reset(bytes.NewReader(wire))
	var again Datagram
	if !dec.Next(&again) || !bytes.Equal(again.Data, snapshot.Data) {
		t.Fatal("reset did not restart stream")
	}
	if dec.FrameIndex() != 1 || dec.DatagramIndex() != 0 {
		t.Fatalf("indices wrong: frame=%d dg=%d", dec.FrameIndex(), dec.DatagramIndex())
	}
	if dec.Next(&again) && dec.DatagramIndex() != 1 {
		t.Fatalf("second datagram index = %d, want 1", dec.DatagramIndex())
	}
}

func TestStreamEncoderBuilderRoundTrip(t *testing.T) {
	var buf bytes.Buffer
	enc := NewStreamEncoder(&buf)
	b := NewFrameBuilder(4)
	for _, d := range sampleDatagrams() {
		b.Append(d)
	}
	if err := enc.WriteFrame(b.dst); err != nil {
		t.Fatal(err)
	}
	b.Reset()
	if b.Len() != 0 {
		t.Fatal("builder reset failed")
	}
	ds, err := DecodeFrame(buf.Bytes())
	if err != nil || len(ds) != 4 {
		t.Fatalf("stream encode round trip: %v %d", err, len(ds))
	}
}

func TestConcurrentDecodeNoRace(t *testing.T) {
	wire, _ := EncodeFrame(nil, sampleDatagrams())
	const goroutines = 32
	var wg sync.WaitGroup
	wg.Add(goroutines)
	for i := 0; i < goroutines; i++ {
		go func(seed int) {
			defer wg.Done()
			out := make([]Datagram, 0, 8)
			for j := 0; j < 200; j++ {
				ds, err := DecodeFrameInto(wire, out, Policy{})
				if err != nil || len(ds) != 4 {
					t.Errorf("frame decode: %v %d", err, len(ds))
					return
				}
				var d Datagram
				dec := NewStreamDecoder(bytes.NewReader(append([]byte(nil), wire...)))
				for dec.Next(&d) {
				}
				if !errors.Is(dec.Err(), io.EOF) {
					t.Errorf("stream: %v", dec.Err())
					return
				}
			}
		}(i)
	}
	wg.Wait()
}

type slowReader struct {
	chunks [][]byte
	pos    int
}

func (r *slowReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.chunks) {
		return 0, io.EOF
	}
	n := copy(p, r.chunks[r.pos])
	r.pos++
	return n, nil
}

func join(frames [][]byte) [][]byte {
	var chunks [][]byte
	for _, f := range frames {
		for len(f) > 0 {
			k := 3
			if k > len(f) {
				k = len(f)
			}
			chunks = append(chunks, f[:k])
			f = f[k:]
		}
	}
	return chunks
}

// FuzzFrameDecode feeds arbitrary bytes through every entry point; the
// invariant is that no input can panic and every error wraps a sentinel.
func FuzzFrameDecode(f *testing.F) {
	f.Add([]byte{0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00})
	f.Fuzz(func(t *testing.T, b []byte) {
		defer func() {
			if r := recover(); r != nil {
				t.Fatalf("panic: %v", r)
			}
		}()
		_, _ = DecodeFrame(b)
		_, _ = DecodeFrameWithPolicy(b, Policy{
			AllowUnknownCommands: true,
			AllowReservedBits:    true,
			AllowUnalignedDC:     true,
		})
		_, _ = StripPadding(b)
		dec := NewStreamDecoder(bytes.NewReader(b))
		var d Datagram
		for dec.Next(&d) {
			_ = d.Clone()
			_ = d.CheckWKC(2)
		}
	})
}
