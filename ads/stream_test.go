package ads

import (
	"bytes"
	"errors"
	"io"
	"math/rand"
	"reflect"
	"testing"
)

func buildMixedStream(t testing.TB, n int) ([]byte, []*Frame) {
	t.Helper()
	target, source := sampleTarget(), sampleSource()
	payloads := allPayloads()
	var stream []byte
	var want []*Frame
	for i := 0; i < n; i++ {
		f := &Frame{
			TCPCommand: CmdAMSCommand,
			Target:     target,
			Source:     source,
			InvokeID:   uint32(i),
			Payload:    payloads[i%len(payloads)],
		}
		raw, err := f.MarshalBinary()
		if err != nil {
			t.Fatal(err)
		}
		stream = append(stream, raw...)
		want = append(want, f)
	}
	return stream, want
}

func frameWireLen(f *Frame) int {
	raw, err := f.MarshalBinary()
	if err != nil {
		panic(err)
	}
	return len(raw)
}

type chunkReader struct {
	data     []byte
	pos      int
	maxChunk int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := r.maxChunk
	if n > len(p) {
		n = len(p)
	}
	if n > len(r.data)-r.pos {
		n = len(r.data) - r.pos
	}
	copy(p[:n], r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

type rngChunkReader struct {
	data []byte
	pos  int
	rng  *rand.Rand
}

func (r *rngChunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := r.rng.Intn(32) + 1
	if n > len(p) {
		n = len(p)
	}
	if n > len(r.data)-r.pos {
		n = len(r.data) - r.pos
	}
	copy(p[:n], r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func framesEqual(a, b []*Frame) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		ra, err := a[i].MarshalBinary()
		if err != nil {
			return false
		}
		rb, err := b[i].MarshalBinary()
		if err != nil {
			return false
		}
		if !bytes.Equal(ra, rb) {
			return false
		}
	}
	return true
}

func decodeAll(t *testing.T, r io.Reader, limit int) ([]*Frame, []int64, error) {
	t.Helper()
	d := NewDecoder(r, WithMaxPayload(limit))
	var got []*Frame
	var offsets []int64
	for {
		f, err := d.Next()
		if errors.Is(err, io.EOF) {
			return got, offsets, nil
		}
		if err != nil {
			return got, offsets, err
		}
		offsets = append(offsets, d.Offset()-int64(frameWireLen(f)))
		got = append(got, f)
	}
}

func TestFragmentationEquivalence(t *testing.T) {
	stream, want := buildMixedStream(t, 60)

	whole, wholeOffsets, err := decodeAll(t, bytes.NewReader(stream), DefaultMaxPayload)
	if err != nil {
		t.Fatal(err)
	}
	if !framesEqual(whole, want) {
		t.Fatal("whole-stream decode mismatch")
	}

	oneByte, oneByteOffsets, err := decodeAll(t, &chunkReader{data: stream, maxChunk: 1}, DefaultMaxPayload)
	if err != nil {
		t.Fatal(err)
	}
	if !framesEqual(oneByte, want) {
		t.Fatal("byte-at-a-time decode mismatch")
	}
	if !reflect.DeepEqual(wholeOffsets, oneByteOffsets) {
		t.Fatalf("offsets differ:\n%v\n%v", wholeOffsets, oneByteOffsets)
	}

	for seed := int64(1); seed <= 10; seed++ {
		r := &rngChunkReader{data: stream, rng: rand.New(rand.NewSource(seed))}
		got, offsets, err := decodeAll(t, r, DefaultMaxPayload)
		if err != nil {
			t.Fatalf("seed %d: %v", seed, err)
		}
		if !framesEqual(got, want) {
			t.Fatalf("seed %d: frame sequence mismatch", seed)
		}
		if !reflect.DeepEqual(offsets, wholeOffsets) {
			t.Fatalf("seed %d: offset sequence mismatch", seed)
		}
	}
}

func TestStickyAndHalfPackets(t *testing.T) {
	stream, want := buildMixedStream(t, 20)

	// Compute frame boundary offsets.
	var boundaries []int
	pos := 0
	for pos < len(stream) {
		frameLen := int(le.Uint32(stream[pos+6:])) + tcpHeaderLen
		boundaries = append(boundaries, pos)
		pos += frameLen
	}

	// A reader that withholds the tail until the first drain, simulating a
	// half packet followed by the sticky arrival of the remainder.
	for _, split := range boundaries[1:] {
		first := &chunkReader{data: stream[:split], maxChunk: 7}
		d := NewDecoder(io.MultiReader(first, bytes.NewReader(stream[split:])))
		var got []*Frame
		for {
			f, err := d.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				t.Fatalf("split %d: %v", split, err)
			}
			got = append(got, f)
		}
		if !framesEqual(got, want) {
			t.Fatalf("split %d: sequence mismatch", split)
		}
	}
}

func TestUnexpectedEOFCarriesOffset(t *testing.T) {
	stream, _ := buildMixedStream(t, 3)
	firstLen := int(le.Uint32(stream[6:])) + tcpHeaderLen
	cut := firstLen + 5

	d := NewDecoder(bytes.NewReader(stream[:cut]))
	if _, err := d.Next(); err != nil {
		t.Fatal(err)
	}
	_, err := d.Next()
	if !errors.Is(err, io.ErrUnexpectedEOF) {
		t.Fatalf("got %v, want ErrUnexpectedEOF", err)
	}
	var de *DecodeError
	if !errors.As(err, &de) || de.Offset != int64(firstLen) {
		t.Fatalf("offset = %v, want %d", err, firstLen)
	}
	if _, err := d.Next(); !errors.Is(err, ErrStreamPoisoned) {
		t.Fatalf("post-error decoder not poisoned: %v", err)
	}
}

type slowReader struct {
	data []byte
	pos  int
}

func (r *slowReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := 3
	if n > len(p) {
		n = len(p)
	}
	if n > len(r.data)-r.pos {
		n = len(r.data) - r.pos
	}
	copy(p[:n], r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func TestBufferCapEnforced(t *testing.T) {
	big := &Frame{
		TCPCommand: CmdAMSCommand,
		Target:     sampleTarget(),
		Source:     sampleSource(),
		Payload:    &WriteRequest{Data: make([]byte, 200)},
	}
	raw, err := big.MarshalBinaryWithLimit(0)
	if err != nil {
		t.Fatal(err)
	}

	const capLimit = 128
	d := NewDecoder(&slowReader{data: raw}, WithMaxPayload(capLimit))
	if _, err := d.Next(); !errors.Is(err, ErrTooLarge) {
		t.Fatalf("slow oversized: got %v, want ErrTooLarge", err)
	}

	d2 := NewDecoder(bytes.NewReader(raw), WithMaxPayload(capLimit))
	if _, err := d2.Next(); !errors.Is(err, ErrTooLarge) {
		t.Fatalf("instant oversized: got %v, want ErrTooLarge", err)
	}

	d3 := NewDecoder(&slowReader{data: make([]byte, capLimit)}, WithMaxPayload(capLimit))
	for d3.end < capLimit {
		if err := d3.fill(); err != nil {
			break
		}
	}
	if cap(d3.buf) > capLimit {
		t.Fatalf("internal buffer %d exceeds cap %d", cap(d3.buf), capLimit)
	}
}

func TestEncoderDecoderRoundTrip(t *testing.T) {
	var buf bytes.Buffer
	enc := NewEncoder(&buf)
	payloads := allPayloads()
	frames := make([]*Frame, 25)
	for i := range frames {
		p := payloads[i%len(payloads)]
		var stateFlags uint16
		if _, ok := p.(adSResponse); ok {
			stateFlags = FlagResponse
		}
		frames[i] = &Frame{
			TCPCommand: CmdAMSCommand,
			Flags:      FlagADS,
			Command:    p.ADSCommand(),
			StateFlags: stateFlags,
			Target:     sampleTarget(),
			Source:     sampleSource(),
			InvokeID:   uint32(i),
			Payload:    p,
		}
		if err := enc.WriteFrame(frames[i]); err != nil {
			t.Fatal(err)
		}
	}
	d := NewDecoder(&chunkReader{data: buf.Bytes(), maxChunk: 13})
	for i := 0; ; i++ {
		f, err := d.Next()
		if errors.Is(err, io.EOF) {
			if i != len(frames) {
				t.Fatalf("decoded %d frames, want %d", i, len(frames))
			}
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		if !reflect.DeepEqual(f, frames[i]) {
			t.Fatalf("frame %d mismatch", i)
		}
	}
}
