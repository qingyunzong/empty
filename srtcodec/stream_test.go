package srtcodec

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"sync"
	"testing"
	"time"
)

type chunkReader struct {
	data []byte
	rng  *rand.Rand
	mode chunkMode
}

type chunkMode int

const (
	chunkWhole chunkMode = iota
	chunkRandom
	chunkByte
)

func (r *chunkReader) Read(p []byte) (int, error) {
	if len(r.data) == 0 {
		return 0, io.EOF
	}
	var n int
	switch r.mode {
	case chunkWhole:
		n = len(p) // Fill the caller's buffer fully: true whole-buffer reads.
	case chunkByte:
		n = 1
	default:
		n = r.rng.Intn(33) + 1
	}
	if n > len(r.data) {
		n = len(r.data)
	}
	m := copy(p, r.data[:n])
	r.data = r.data[m:]
	return m, nil
}

type decodedFrame struct {
	Type          PacketType
	SeqNo         uint32
	Socket        uint32
	Position      uint8
	Order         bool
	MessageNumber uint32
	Payload       []byte
	NAK           []NAKRange
}

func drain(t *testing.T, data []byte, mode chunkMode, opts ...Option) ([]decodedFrame, []*FrameError) {
	t.Helper()
	dec, err := NewDecoder(&chunkReader{
		data: append([]byte(nil), data...),
		rng:  rand.New(rand.NewSource(42)),
		mode: mode,
	}, opts...)
	if err != nil {
		t.Fatalf("NewDecoder: %v", err)
	}
	var frames []decodedFrame
	var rejects []*FrameError
	for {
		pkt, err := dec.Next()
		if err == io.EOF {
			return frames, rejects
		}
		if err != nil {
			var fe *FrameError
			if errors.As(err, &fe) {
				rejects = append(rejects, fe)
				return frames, rejects
			}
			t.Fatalf("unexpected error: %v", err)
		}
		frames = append(frames, snapshot(pkt))
	}
}

func snapshot(pkt *Packet) decodedFrame {
	f := decodedFrame{
		Type:          pkt.Type,
		SeqNo:         pkt.SeqNo,
		Socket:        pkt.Socket,
		Position:      pkt.Position,
		Order:         pkt.Order,
		MessageNumber: pkt.MessageNumber,
	}
	f.Payload = append(f.Payload, pkt.Payload...)
	if len(pkt.NAK) > 0 {
		f.NAK = append([]NAKRange(nil), pkt.NAK...)
	}
	return f
}

func buildStream(t *testing.T, packets []*Packet) []byte {
	t.Helper()
	var stream []byte
	for _, p := range packets {
		stream = AppendFrame(stream, mustEncode(t, p))
	}
	return stream
}

func TestFragmentationEquivalence(t *testing.T) {
	stream := buildStream(t, samplePackets())
	whole, wErr := drain(t, stream, chunkWhole)
	random, rErr := drain(t, stream, chunkRandom)
	oneByte, bErr := drain(t, stream, chunkByte)

	if len(wErr) != 0 || len(rErr) != 0 || len(bErr) != 0 {
		t.Fatalf("clean stream rejected: %v %v %v", wErr, rErr, bErr)
	}
	if len(whole) != len(samplePackets()) || len(random) != len(whole) || len(oneByte) != len(whole) {
		t.Fatalf("frame count mismatch: %d %d %d want %d", len(whole), len(random), len(oneByte), len(samplePackets()))
	}
	for i := range whole {
		if whole[i].Type != random[i].Type || whole[i].Type != oneByte[i].Type {
			t.Fatalf("frame %d type mismatch", i)
		}
		if whole[i].SeqNo != random[i].SeqNo || whole[i].SeqNo != oneByte[i].SeqNo {
			t.Fatalf("frame %d seq mismatch", i)
		}
		if !framesEqual(whole[i], random[i]) || !framesEqual(whole[i], oneByte[i]) {
			t.Fatalf("frame %d content mismatch:\nwhole=%+v\nrandom=%+v\nbyte=%+v", i, whole[i], random[i], oneByte[i])
		}
	}
}

func framesEqual(a, b decodedFrame) bool {
	if a.Type != b.Type || a.SeqNo != b.SeqNo || a.Socket != b.Socket ||
		a.Position != b.Position || a.Order != b.Order || a.MessageNumber != b.MessageNumber {
		return false
	}
	if !bytes.Equal(a.Payload, b.Payload) {
		return false
	}
	if len(a.NAK) != len(b.NAK) {
		return false
	}
	for i := range a.NAK {
		if a.NAK[i] != b.NAK[i] {
			return false
		}
	}
	return true
}

func TestRejectionPositionConsistent(t *testing.T) {
	good := buildStream(t, samplePackets())

	t.Run("truncated frame", func(t *testing.T) {
		stream := append(good, 0, 0, 0, 16, 1, 2, 3) // length 16, only 3 body bytes
		_, w := drain(t, stream, chunkWhole)
		_, r := drain(t, stream, chunkRandom)
		_, b := drain(t, stream, chunkByte)
		if len(w) != 1 || len(r) != 1 || len(b) != 1 {
			t.Fatalf("expected one rejection per mode, got %d %d %d", len(w), len(r), len(b))
		}
		for _, fe := range [][]*FrameError{w, r, b} {
			if !errors.Is(fe[0].Err, ErrTruncated) || fe[0].At != int64(len(good)) || fe[0].Size != 16 {
				t.Fatalf("bad rejection: %+v", fe[0])
			}
		}
	})

	t.Run("malformed frame", func(t *testing.T) {
		bad := Frame(controlPacket(0x0042, nil)) // unsupported control type
		stream := append(append([]byte(nil), good...), bad...)
		_, w := drain(t, stream, chunkWhole)
		_, r := drain(t, stream, chunkRandom)
		_, b := drain(t, stream, chunkByte)
		for _, fe := range [][]*FrameError{w, r, b} {
			if len(fe) != 1 || !errors.Is(fe[0].Err, ErrUnsupportedType) || fe[0].At != int64(len(good)) {
				t.Fatalf("bad rejection: %+v", fe)
			}
		}
	})
}

func TestDecoderPermanentlyBroken(t *testing.T) {
	stream := Frame(controlPacket(0x0042, nil))
	dec, err := NewDecoder(bytes.NewReader(stream))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := dec.Next(); !errors.Is(err, ErrUnsupportedType) {
		t.Fatalf("want unsupported type, got %v", err)
	}
	if _, err := dec.Next(); !errors.Is(err, ErrBroken) {
		t.Fatalf("want broken decoder, got %v", err)
	}
}

func TestBufferLimit(t *testing.T) {
	t.Run("default cap", func(t *testing.T) {
		dec, err := NewDecoder(bytes.NewReader(nil))
		if err != nil {
			t.Fatal(err)
		}
		if dec.MaxBuffer() != DefaultMaxBuffer {
			t.Fatalf("default bound = %d", dec.MaxBuffer())
		}
	})

	t.Run("option enforced", func(t *testing.T) {
		const limit = 64
		bigPkt := bytes.Repeat([]byte{0x11}, limit) // packet body of 64 bytes > 64-4
		stream := Frame(bigPkt)
		dec, err := NewDecoder(bytes.NewReader(stream), WithMaxBuffer(limit))
		if err != nil {
			t.Fatal(err)
		}
		_, err = dec.Next()
		if !errors.Is(err, ErrBufferLimit) {
			t.Fatalf("want buffer limit, got %v", err)
		}
		if dec.Buffered() > limit {
			t.Fatalf("buffered %d exceeds limit %d", dec.Buffered(), limit)
		}
	})

	t.Run("invariant under byte feed", func(t *testing.T) {
		const limit = 96
		stream := buildStream(t, samplePackets())
		dec, err := NewDecoder(
			&chunkReader{data: stream, mode: chunkByte},
			WithMaxBuffer(limit),
		)
		if err != nil {
			t.Fatal(err)
		}
		for {
			if dec.Buffered() > limit {
				t.Fatalf("buffered %d exceeds limit %d", dec.Buffered(), limit)
			}
			_, err := dec.Next()
			if err == io.EOF || err != nil {
				break
			}
		}
	})

	t.Run("invalid option", func(t *testing.T) {
		if _, err := NewDecoder(bytes.NewReader(nil), WithMaxBuffer(3)); !errors.Is(err, ErrBufferLimit) {
			t.Fatalf("want option error, got %v", err)
		}
	})
}

func TestFeedHelper(t *testing.T) {
	stream := buildStream(t, samplePackets())
	dec, err := Feed(stream)
	if err != nil {
		t.Fatal(err)
	}
	count := 0
	for {
		_, err := dec.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		count++
	}
	if count != len(samplePackets()) {
		t.Fatalf("decoded %d frames, want %d", count, len(samplePackets()))
	}
}

func TestStreamEndCases(t *testing.T) {
	t.Run("nil reader rejected", func(t *testing.T) {
		if _, err := NewDecoder(nil); !errors.Is(err, ErrMalformed) {
			t.Fatalf("want malformed, got %v", err)
		}
	})
	t.Run("empty stream", func(t *testing.T) {
		dec, err := Feed(nil)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := dec.Next(); err != io.EOF {
			t.Fatalf("want clean EOF, got %v", err)
		}
	})

	t.Run("half length prefix", func(t *testing.T) {
		dec, err := Feed([]byte{0, 1})
		if err != nil {
			t.Fatal(err)
		}
		_, err = dec.Next()
		var fe *FrameError
		if !errors.As(err, &fe) || !errors.Is(err, ErrTruncated) || fe.At != 0 {
			t.Fatalf("want truncated at 0, got %v", err)
		}
	})

	t.Run("half packet body", func(t *testing.T) {
		stream := Frame(make([]byte, HeaderSize))
		stream = stream[:len(stream)-2] // drop two body bytes
		dec, err := Feed(stream)
		if err != nil {
			t.Fatal(err)
		}
		_, err = dec.Next()
		var fe *FrameError
		if !errors.As(err, &fe) || !errors.Is(err, ErrTruncated) || fe.Size != HeaderSize {
			t.Fatalf("want truncated frame, got %v", err)
		}
	})

	t.Run("oversized prefix", func(t *testing.T) {
		stream := Frame(make([]byte, 100))
		dec, err := Feed(stream, WithMaxBuffer(64))
		if err != nil {
			t.Fatal(err)
		}
		_, err = dec.Next()
		var fe *FrameError
		if !errors.As(err, &fe) || !errors.Is(err, ErrBufferLimit) || fe.At != 0 {
			t.Fatalf("want buffer limit at 0, got %v", err)
		}
	})
}

func TestConcurrentDecoders(t *testing.T) {
	stream := buildStream(t, samplePackets())
	const channels = 32
	var wg sync.WaitGroup
	errCh := make(chan error, channels)
	for c := 0; c < channels; c++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			dec, err := NewDecoder(&chunkReader{
				data: append([]byte(nil), stream...),
				rng:  rand.New(rand.NewSource(seed)),
				mode: chunkRandom,
			})
			if err != nil {
				errCh <- err
				return
			}
			got := 0
			for {
				pkt, err := dec.Next()
				if err == io.EOF {
					break
				}
				if err != nil {
					errCh <- err
					return
				}
				if _, err := Encode(pkt); err != nil {
					errCh <- err
					return
				}
				got++
			}
			if got != len(samplePackets()) {
				errCh <- fmt.Errorf("channel decoded %d frames", got)
			}
		}(int64(c + 1))
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}
}

func BenchmarkMixedStream(b *testing.B) {
	packets := samplePackets()
	var stream []byte
	for _, p := range packets {
		stream = AppendFrame(stream, mustEncode(b, p))
	}
	rng := rand.New(rand.NewSource(1))
	b.SetBytes(int64(len(stream) / len(packets)))
	b.ReportAllocs()
	b.ResetTimer()
	var frames int64
	for i := 0; i < b.N; i++ {
		dec, err := NewDecoder(&chunkReader{
			data: append([]byte(nil), stream...),
			rng:  rng,
			mode: chunkRandom,
		})
		if err != nil {
			b.Fatal(err)
		}
		for {
			_, err := dec.Next()
			if err == io.EOF {
				break
			}
			if err != nil {
				b.Fatal(err)
			}
			frames++
		}
	}
	b.StopTimer()
	b.ReportMetric(float64(frames)/b.Elapsed().Seconds(), "frames/s")
}

func TestThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput check skipped in short mode")
	}
	packets := samplePackets()
	var stream []byte
	for _, p := range packets {
		stream = AppendFrame(stream, mustEncode(t, p))
	}
	const targetFrames = 250000
	dec, err := NewDecoder(bytes.NewReader(repeatStream(stream, targetFrames/len(packets)+1)))
	if err != nil {
		t.Fatal(err)
	}
	frames := 0
	start := time.Now()
	for frames < targetFrames {
		_, err := dec.Next()
		if err != nil {
			t.Fatal(err)
		}
		frames++
	}
	elapsed := time.Since(start)
	fps := float64(frames) / elapsed.Seconds()
	t.Logf("decoded %d frames at %.0f frames/s", frames, fps)
	if fps < 250000 {
		t.Fatalf("throughput %.0f frames/s below 250000", fps)
	}
}

func repeatStream(stream []byte, times int) []byte {
	out := make([]byte, 0, len(stream)*times)
	for i := 0; i < times; i++ {
		out = append(out, stream...)
	}
	return out
}
