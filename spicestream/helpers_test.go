package spicestream_test

import (
	"bytes"
	"encoding/binary"
	"io"
	"math/rand"
	"testing"

	"prescreen.local/ps-cc6a3daa3c/spicestream"
)

type chunkReader struct {
	data  []byte
	pos   int
	chunk int
}

func (r *chunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := len(p)
	if r.chunk > 0 && n > r.chunk {
		n = r.chunk
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	if n == 0 {
		return 0, nil
	}
	copy(p[:n], r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

type randomChunkReader struct {
	data []byte
	pos  int
	rng  *rand.Rand
	max  int
}

func (r *randomChunkReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := len(p)
	chunk := r.rng.Intn(r.max) + 1
	if n > chunk {
		n = chunk
	}
	if remaining := len(r.data) - r.pos; n > remaining {
		n = remaining
	}
	copy(p[:n], r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

type cyclicReader struct {
	frame []byte
	pos   int
}

func (r *cyclicReader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	written := 0
	for written < len(p) {
		chunk := r.frame[r.pos:]
		n := copy(p[written:], chunk)
		written += n
		r.pos += n
		if r.pos == len(r.frame) {
			r.pos = 0
		}
		if n == 0 {
			break
		}
	}
	return written, nil
}

func encodeMiniFrame(t testing.TB, messageType uint16, payload []byte) []byte {
	t.Helper()
	frame := spicestream.Frame{
		Header: spicestream.Header{
			Format: spicestream.FormatMini,
			Type:   messageType,
			Size:   uint32(len(payload)),
		},
		Body: payload,
	}
	data, err := spicestream.EncodeFrame(frame)
	if err != nil {
		t.Fatalf("EncodeFrame mini: %v", err)
	}
	return data
}

func appendLE16(dst []byte, value uint16) []byte {
	var encoded [2]byte
	binary.LittleEndian.PutUint16(encoded[:], value)
	return append(dst, encoded[:]...)
}

func appendLE32(dst []byte, value uint32) []byte {
	var encoded [4]byte
	binary.LittleEndian.PutUint32(encoded[:], value)
	return append(dst, encoded[:]...)
}

func buildMiniStream(frameCount, payloadLength int) []byte {
	var stream bytes.Buffer
	writer := spicestream.NewWriter(&stream)
	types := []uint16{101, 102, 103, 104, 105, 122, spicestream.MessageDisplayDrawFill}
	for i := 0; i < frameCount; i++ {
		payload := make([]byte, payloadLength)
		for j := range payload {
			payload[j] = byte(i + j)
		}
		frame := &spicestream.Frame{
			Header: spicestream.Header{
				Format: spicestream.FormatMini,
				Type:   types[i%len(types)],
				Size:   uint32(len(payload)),
			},
			Body: payload,
		}
		if err := writer.WriteFrame(frame); err != nil {
			panic(err)
		}
	}
	return stream.Bytes()
}

func validSubListBody() []byte {
	body := []byte("main-body")
	body = appendLE16(body, 2)
	body = appendLE32(body, 19)
	body = appendLE32(body, 28)
	body = appendLE16(body, spicestream.MessageCommonPing)
	body = appendLE32(body, 3)
	body = append(body, 'a', 'b', 'c')
	body = appendLE16(body, spicestream.MessageFirstChannelSpecific+2)
	body = appendLE32(body, 2)
	body = append(body, 'x', 'y')
	if len(body) != 36 {
		panic("invalid test sub-list body length")
	}
	return body
}

func validSubListFrame(t *testing.T) ([]byte, []byte) {
	t.Helper()
	body := validSubListBody()
	frame := spicestream.Frame{
		Header: spicestream.Header{
			Format:        spicestream.FormatFull,
			Serial:        42,
			Type:          spicestream.MessageFirstChannelSpecific + 2,
			Size:          uint32(len(body)),
			SubListOffset: 9,
		},
		Body: body,
	}
	data, err := spicestream.EncodeFrame(frame)
	if err != nil {
		t.Fatalf("EncodeFrame full sub-list: %v", err)
	}
	return data, body
}

func readAllFrames(t *testing.T, reader *spicestream.Reader) []*spicestream.Frame {
	t.Helper()
	var frames []*spicestream.Frame
	for {
		frame, err := reader.ReadFrame()
		if err == io.EOF {
			return frames
		}
		if err != nil {
			t.Fatalf("ReadFrame: %v", err)
		}
		frames = append(frames, frame)
	}
}

func newDeterministicRand(seed int) *rand.Rand {
	return rand.New(rand.NewSource(int64(seed + 1)))
}
