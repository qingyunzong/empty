package frame_test

import (
	"encoding/binary"
	"io"
	"math/rand"
	"testing"

	"prescreen.local/ps-12cf95698b/opcua/frame"
)

var testLimits = frame.DefaultLimits()

func mustEncode(t *testing.T, f frame.Frame, lim frame.Limits) []byte {
	t.Helper()
	b, err := frame.AppendFrame(nil, f, lim)
	if err != nil {
		t.Fatalf("AppendFrame(%s/%c): unexpected error: %v", f.MessageType, f.ChunkType, err)
	}
	return b
}

func mustDecode(t *testing.T, b []byte, lim frame.Limits) frame.Frame {
	t.Helper()
	f, n, err := frame.DecodeFrame(b, lim)
	if err != nil {
		t.Fatalf("DecodeFrame: unexpected error: %v\nframe=% x", err, b)
	}
	if n != len(b) {
		t.Fatalf("DecodeFrame consumed %d bytes, frame buffer has %d", n, len(b))
	}
	return f
}

// rawFrame builds a wire frame bypassing the encoder's combination checks, so
// tests can feed illegal type/chunk pairs to the decoder.
func rawFrame(typ string, chunk byte, body []byte) []byte {
	b := make([]byte, frame.HeaderSize+len(body))
	copy(b[0:3], typ)
	b[3] = chunk
	binary.LittleEndian.PutUint32(b[4:8], uint32(len(b)))
	copy(b[frame.HeaderSize:], body)
	return b
}

// randSliceReader presents data through reads of random sizes in [min,max].
type randSliceReader struct {
	data []byte
	pos  int
	rng  *rand.Rand
	min  int
	max  int
}

func newRandSliceReader(data []byte, seed int64, min, max int) *randSliceReader {
	if min < 1 {
		min = 1
	}
	if max < min {
		max = min
	}
	return &randSliceReader{data: data, rng: rand.New(rand.NewSource(seed)), min: min, max: max}
}

func (r *randSliceReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	remaining := len(r.data) - r.pos
	n := r.min + r.rng.Intn(r.max-r.min+1)
	if n > remaining {
		n = remaining
	}
	if n > len(p) {
		n = len(p)
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

// oneByteReader returns exactly one byte per read.
type oneByteReader struct {
	data []byte
	pos  int
}

func (r *oneByteReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	if len(p) == 0 {
		return 0, nil
	}
	p[0] = r.data[r.pos]
	r.pos++
	return 1, nil
}

// eofAfterReader serves at most limit bytes then EOF (or a read error).
type truncReader struct {
	data  []byte
	limit int
	pos   int
}

func (r *truncReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) || r.pos >= r.limit {
		return 0, io.EOF
	}
	n := len(p)
	if max := r.limit - r.pos; n > max {
		n = max
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}
