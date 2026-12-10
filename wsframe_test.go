package wsframe

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"testing"
)

func makeMaskedText(payload []byte) []byte {
	frame := append([]byte{0x81, 0x80 | byte(len(payload))}, make([]byte, 4)...)
	key := [4]byte{0x12, 0x34, 0x56, 0x78}
	copy(frame[2:6], key[:])
	for i := range payload {
		frame = append(frame, payload[i]^key[i&3])
	}
	return frame
}

type splitReader struct {
	data      []byte
	pos       int
	splitSize int
}

func (r *splitReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := r.splitSize
	if n > len(p) {
		n = len(p)
	}
	if n > len(r.data)-r.pos {
		n = len(r.data) - r.pos
	}
	copy(p, r.data[r.pos:r.pos+n])
	r.pos += n
	return n, nil
}

func TestDecoderArbitrarySplits(t *testing.T) {
	key := [4]byte{9, 8, 7, 6}
	ping := []byte{0x89, 0x80 | 3, key[0], key[1], key[2], key[3], 'a' ^ key[0], 'b' ^ key[1], 'c' ^ key[2]}

	fragments := [][]byte{
		{0x01, 0x81, 0, 0, 0, 0, 0xE4},
		{0x00, 0x82, 0, 0, 0, 0, 0xB8, 0xAD},
		{0x00, 0x80, 0, 0, 0, 0},
		{0x8A, 0x82, 0, 0, 0, 0, 0x11, 0x22},
		{0x80, 0x81, 0, 0, 0, 0, 0x21},
	}

	var stream bytes.Buffer
	for _, fragment := range fragments {
		stream.Write(fragment)
	}
	stream.Write(ping)
	stream.Write(makeMaskedText([]byte("abc")))

	want := []struct {
		opcode  Opcode
		fin     bool
		payload string
	}{
		{Text, false, "\xE4"},
		{Continuation, false, "\xB8\xAD"},
		{Continuation, false, ""},
		{Pong, true, "\x11\x22"},
		{Continuation, true, "\x21"},
		{Ping, true, "abc"},
		{Text, true, "abc"},
	}

	for split := 1; split <= stream.Len()+1; split++ {
		t.Run(fmt.Sprintf("split-%d", split), func(t *testing.T) {
			decoder, err := NewDecoder(&splitReader{data: append([]byte(nil), stream.Bytes()...), splitSize: split}, Config{
				Direction:       ClientToServer,
				MaxFramePayload: 1024,
			})
			if err != nil {
				t.Fatal(err)
			}
			for _, expected := range want {
				frame, err := decoder.ReadFrame()
				if err != nil {
					t.Fatalf("split %d: %v", split, err)
				}
				if frame.Opcode != expected.opcode || frame.Fin != expected.fin || string(frame.Payload) != expected.payload {
					t.Fatalf("split %d: got opcode=%v fin=%v payload=%q, want opcode=%v fin=%v payload=%q",
						split, frame.Opcode, frame.Fin, frame.Payload, expected.opcode, expected.fin, expected.payload)
				}
			}
			if _, err := decoder.ReadFrame(); !errors.Is(err, io.EOF) {
				t.Fatalf("split %d: expected EOF, got %v", split, err)
			}
		})
	}
}

func TestDecoderSplitEquivalenceWithRandomStream(t *testing.T) {
	stream := make([]byte, 0, 4096)
	stream = append(stream, maskedFrame(Text, false, []byte{0xE4, 0xB8})...)
	stream = append(stream, maskedFrame(Ping, true, []byte("ping"))...)
	stream = append(stream, maskedFrame(Continuation, false, []byte{0xAD, 0x61})...)
	stream = append(stream, maskedFrame(Pong, true, []byte("pong"))...)
	stream = append(stream, maskedFrame(Continuation, true, []byte("b"))...)
	stream = append(stream, maskedFrame(Binary, true, []byte{0, 1, 2, 3})...)
	stream = append(stream, maskedFrame(Close, true, []byte{0x03, 0xE8})...)

	referenceDecoder, err := NewDecoder(bytes.NewReader(append([]byte(nil), stream...)), Config{Direction: ClientToServer, MaxFramePayload: 128})
	if err != nil {
		t.Fatal(err)
	}
	type decodedFrame struct {
		fin     bool
		opcode  Opcode
		payload string
	}
	var reference []decodedFrame
	for {
		frame, err := referenceDecoder.ReadFrame()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		reference = append(reference, decodedFrame{frame.Fin, frame.Opcode, string(frame.Payload)})
	}

	for split := 1; split <= len(stream); split++ {
		decoder, err := NewDecoder(&splitReader{data: append([]byte(nil), stream...), splitSize: split}, Config{Direction: ClientToServer, MaxFramePayload: 128})
		if err != nil {
			t.Fatal(err)
		}
		for index, expected := range reference {
			frame, err := decoder.ReadFrame()
			if err != nil {
				t.Fatalf("split %d frame %d: %v", split, index, err)
			}
			actual := decodedFrame{frame.Fin, frame.Opcode, string(frame.Payload)}
			if actual != expected {
				t.Fatalf("split %d frame %d: got %#v, want %#v", split, index, actual, expected)
			}
		}
		if _, err := decoder.ReadFrame(); !errors.Is(err, io.EOF) {
			t.Fatalf("split %d: expected EOF, got %v", split, err)
		}
	}
}
