package hsrpv2

import (
	"bytes"
	"encoding/binary"
	"errors"
	"math/rand"
	"reflect"
	"sync"
	"testing"
)

// streamFrame returns the stream encapsulation of an already encoded
// packet (used for both valid and deliberately corrupt frames).
func streamFrame(pkt []byte) []byte {
	out := binary.BigEndian.AppendUint16(nil, uint16(len(pkt)))
	return append(out, pkt...)
}

func mustStreamFrame(t *testing.T, f *Frame) []byte {
	t.Helper()
	out, err := AppendStream(nil, f)
	if err != nil {
		t.Fatalf("AppendStream: %v", err)
	}
	return out
}

// buildMixedStream returns a stream of valid advertisements interleaved
// with corrupt (but well-framed) ones.
func buildMixedStream(t *testing.T) []byte {
	t.Helper()
	hello := mustMarshal(t, helloFrame())
	var stream []byte
	stream = append(stream, mustStreamFrame(t, helloFrame())...)
	stream = append(stream, mustStreamFrame(t, fullFrameV6())...)
	stream = append(stream, streamFrame(mutate(hello, func(b []byte) { b[1] = 3 }))...) // bad opcode
	stream = append(stream, mustStreamFrame(t, resignFrame())...)
	stream = append(stream, streamFrame(mutate(hello, func(b []byte) { b[4], b[5] = 0x10, 0x00 }))...) // group 4096
	stream = append(stream, streamFrame(append(bytes.Clone(hello), 0x09, 0x00))...)                    // unknown TLV type
	stream = append(stream, streamFrame(append(bytes.Clone(hello), byte(TLVTextAuth), 40))...)         // TLV overruns packet
	stream = append(stream, mustStreamFrame(t, fullFrameV6())...)
	stream = append(stream, mustStreamFrame(t, helloFrame())...)
	return stream
}

type outcome struct {
	frame *Frame
	err   *FrameError
}

// decodeAll feeds chunks to a fresh decoder and collects every produced
// frame and rejection.
func decodeAll(t *testing.T, chunks ...[]byte) []outcome {
	t.Helper()
	d := NewDecoder()
	var out []outcome
	for _, c := range chunks {
		if _, err := d.Write(c); err != nil {
			t.Fatalf("Write: %v", err)
		}
		for {
			f, err := d.Next()
			if f == nil && err == nil {
				break
			}
			var fe *FrameError
			if err != nil && !errors.As(err, &fe) {
				t.Fatalf("Next returned non-FrameError: %v", err)
			}
			out = append(out, outcome{frame: f, err: fe})
		}
	}
	if d.Buffered() != 0 {
		t.Fatalf("decoder left %d undelivered bytes", d.Buffered())
	}
	return out
}

func equalOutcomes(a, b []outcome) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		oa, ob := a[i], b[i]
		if (oa.frame == nil) != (ob.frame == nil) {
			return false
		}
		if oa.frame != nil && !reflect.DeepEqual(oa.frame, ob.frame) {
			return false
		}
		if (oa.err == nil) != (ob.err == nil) {
			return false
		}
		if oa.err != nil && (oa.err.Offset != ob.err.Offset || oa.err.Error() != ob.err.Error()) {
			return false
		}
	}
	return true
}

func TestStreamEquivalence(t *testing.T) {
	stream := buildMixedStream(t)
	reference := decodeAll(t, stream)
	if len(reference) == 0 {
		t.Fatal("reference decode produced no outcomes")
	}

	check := func(name string, chunks ...[]byte) {
		t.Helper()
		if got := decodeAll(t, chunks...); !equalOutcomes(got, reference) {
			t.Fatalf("%s: outcomes differ from whole-stream reference", name)
		}
	}

	t.Run("byte by byte", func(t *testing.T) {
		chunks := make([][]byte, 0, len(stream))
		for _, b := range stream {
			chunks = append(chunks, []byte{b})
		}
		check("byte-by-byte", chunks...)
	})

	t.Run("random splits", func(t *testing.T) {
		for seed := int64(1); seed <= 30; seed++ {
			rng := rand.New(rand.NewSource(seed))
			var chunks [][]byte
			for off := 0; off < len(stream); {
				n := 1 + rng.Intn(13)
				if n > len(stream)-off {
					n = len(stream) - off
				}
				chunks = append(chunks, stream[off:off+n])
				off += n
			}
			check("random split", chunks...)
		}
	})

	t.Run("every two way split", func(t *testing.T) {
		for i := 0; i <= len(stream); i++ {
			check("two-way split", stream[:i], stream[i:])
		}
	})
}

func TestStreamTruncatedTailWaits(t *testing.T) {
	stream := buildMixedStream(t)
	// A stream ending mid-frame must yield every complete frame and then
	// simply wait for more bytes instead of reporting an error.
	cut := len(stream) - 3
	d := NewDecoder()
	if _, err := d.Write(stream[:cut]); err != nil {
		t.Fatalf("Write: %v", err)
	}
	count := 0
	for {
		f, err := d.Next()
		if f == nil && err == nil {
			break
		}
		if err != nil {
			var fe *FrameError
			if !errors.As(err, &fe) {
				t.Fatalf("unexpected error: %v", err)
			}
			continue // deliberately corrupt frames in the mixed stream
		}
		count++
	}
	if count == 0 {
		t.Fatal("no frames decoded")
	}
	if d.Buffered() == 0 {
		t.Fatal("expected leftover partial frame bytes")
	}
	// Feeding the missing tail delivers the final frame.
	if _, err := d.Write(stream[cut:]); err != nil {
		t.Fatalf("Write tail: %v", err)
	}
	f, err := d.Next()
	if err != nil || f == nil {
		t.Fatalf("final frame: f=%v err=%v", f, err)
	}
}

func TestStreamInvalidLengthPrefix(t *testing.T) {
	good := mustStreamFrame(t, helloFrame())

	t.Run("too small", func(t *testing.T) {
		stream := append([]byte{0x00, 0x05, 1, 2, 3, 4, 5}, good...)
		d := NewDecoder()
		if _, err := d.Write(stream); err != nil {
			t.Fatalf("Write: %v", err)
		}
		_, err := d.Next()
		var fe *FrameError
		if !errors.As(err, &fe) || !errors.Is(err, ErrFrameLength) {
			t.Fatalf("got %v, want FrameError wrapping ErrFrameLength", err)
		}
		if fe.Offset != 0 {
			t.Fatalf("offset = %d, want 0", fe.Offset)
		}
		// The error is sticky: the stream cannot be resynchronized.
		if _, err2 := d.Next(); err2 != err {
			t.Fatalf("sticky Next: got %v, want %v", err2, err)
		}
		if _, err2 := d.Write(good); err2 != err {
			t.Fatalf("sticky Write: got %v, want %v", err2, err)
		}
		d.Reset()
		if _, err := d.Write(good); err != nil {
			t.Fatalf("Write after Reset: %v", err)
		}
		if f, err := d.Next(); err != nil || f == nil {
			t.Fatalf("Next after Reset: f=%v err=%v", f, err)
		}
	})

	t.Run("exceeds max frame", func(t *testing.T) {
		stream := append([]byte{0x10, 0x00}, good...) // declares 4096 > 2048
		d := NewDecoder()
		if _, err := d.Write(stream); err != nil {
			t.Fatalf("Write: %v", err)
		}
		if _, err := d.Next(); !errors.Is(err, ErrFrameLength) {
			t.Fatalf("got %v, want ErrFrameLength", err)
		}
	})
}

func TestDecoderMemoryBound(t *testing.T) {
	if d := NewDecoder(); d.maxBuffer != DefaultMaxBufferSize || DefaultMaxBufferSize > 4<<20 {
		t.Fatalf("default buffer limit = %d, want <= 4 MiB", d.maxBuffer)
	}

	d, err := NewDecoderE(WithMaxFrameSize(64), WithMaxBufferSize(96))
	if err != nil {
		t.Fatalf("NewDecoderE: %v", err)
	}
	// Two complete 21-byte frames followed by an incomplete third frame.
	pkt := mustMarshal(t, helloFrame()) // 19 bytes
	frame := streamFrame(pkt)           // 21 bytes
	var stream []byte
	stream = append(stream, frame...)
	stream = append(stream, frame...)
	stream = append(stream, frame[:10]...) // partial third frame
	if len(stream) > 96 {
		t.Fatalf("test stream too large: %d", len(stream))
	}
	if _, err := d.Write(stream); err != nil {
		t.Fatalf("Write: %v", err)
	}
	// Buffer holds 52 bytes; writing another 48 would exceed 96.
	if _, err := d.Write(make([]byte, 48)); !errors.Is(err, ErrBufferFull) {
		t.Fatalf("got %v, want ErrBufferFull", err)
	}
	// Capacity must never exceed the configured limit.
	if cap(d.buf) > 96 {
		t.Fatalf("buffer capacity %d exceeds limit 96", cap(d.buf))
	}
	// Drain the complete frame, then the write can be retried after reset.
	f, err := d.Next()
	if err != nil || f == nil {
		t.Fatalf("Next: f=%v err=%v", f, err)
	}
	d.Reset()
	if _, err := d.Write(mustStreamFrame(t, helloFrame())); err != nil {
		t.Fatalf("Write after Reset: %v", err)
	}
}

func TestDecoderOptionValidation(t *testing.T) {
	if _, err := NewDecoderE(WithMaxFrameSize(MinPacketLen - 1)); err == nil {
		t.Fatal("expected error for too-small frame size")
	}
	if _, err := NewDecoderE(WithMaxFrameSize(128), WithMaxBufferSize(64)); err == nil {
		t.Fatal("expected error for buffer smaller than frame")
	}
	if _, err := NewDecoderE(WithMaxFrameSize(128), WithMaxBufferSize(128)); err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
}

func TestConcurrentDecoders(t *testing.T) {
	stream := buildMixedStream(t)
	reference := decodeAll(t, stream)

	const workers = 16
	results := make([][]outcome, workers)
	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(int64(w) + 1))
			d := NewDecoder()
			var out []outcome
			for off := 0; off < len(stream); {
				n := 1 + rng.Intn(31)
				if n > len(stream)-off {
					n = len(stream) - off
				}
				if _, err := d.Write(stream[off : off+n]); err != nil {
					t.Errorf("worker %d Write: %v", w, err)
					return
				}
				off += n
				for {
					f, err := d.Next()
					if f == nil && err == nil {
						break
					}
					var fe *FrameError
					if err != nil && !errors.As(err, &fe) {
						t.Errorf("worker %d: non-FrameError: %v", w, err)
						return
					}
					out = append(out, outcome{frame: f, err: fe})
				}
			}
			results[w] = out
		}(w)
	}
	wg.Wait()
	for w := 0; w < workers; w++ {
		if !equalOutcomes(results[w], reference) {
			t.Fatalf("worker %d: outcomes differ from reference", w)
		}
	}
}

func TestEncoderDecoderRoundTrip(t *testing.T) {
	var buf bytes.Buffer
	enc := NewEncoder(&buf)
	frames := []*Frame{helloFrame(), fullFrameV6(), resignFrame()}
	for _, f := range frames {
		if err := enc.Encode(f); err != nil {
			t.Fatalf("Encode: %v", err)
		}
	}
	d := NewDecoder()
	if _, err := d.Write(buf.Bytes()); err != nil {
		t.Fatalf("Write: %v", err)
	}
	for _, want := range frames {
		got, err := d.Next()
		if err != nil {
			t.Fatalf("Next: %v", err)
		}
		if !reflect.DeepEqual(got, want) {
			t.Fatalf("got %+v, want %+v", got, want)
		}
	}
	if f, err := d.Next(); f != nil || err != nil {
		t.Fatalf("expected stream end, got f=%v err=%v", f, err)
	}
}
