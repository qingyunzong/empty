package wsframe

import (
	"io"
	"testing"
)

type repeatingReader struct {
	frame []byte
	pos   int
	left  int
}

func (r *repeatingReader) Read(p []byte) (int, error) {
	if r.left == 0 {
		return 0, io.EOF
	}
	n := copy(p, r.frame[r.pos:])
	r.pos += n
	if r.pos == len(r.frame) {
		r.pos = 0
	}
	r.left--
	return n, nil
}

func BenchmarkDecoderClientFrames(b *testing.B) {
	frame := []byte{0x89, 0x81, 0x12, 0x34, 0x56, 0x78, 'a' ^ 0x12}
	reader := &repeatingReader{frame: frame, left: b.N}
	decoder, err := NewDecoder(reader, Config{Direction: ClientToServer})
	if err != nil {
		b.Fatal(err)
	}

	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := decoder.ReadFrame(); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkReassemblerClientFrames(b *testing.B) {
	frame := []byte{0x81, 0x80, 0x12, 0x34, 0x56, 0x78}
	reader := &repeatingReader{frame: frame, left: b.N}
	reassembler, err := NewReassembler(reader, Config{Direction: ClientToServer})
	if err != nil {
		b.Fatal(err)
	}

	b.SetBytes(int64(len(frame)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		event, err := reassembler.ReadEvent()
		if err != nil || event.Kind != MessageEvent {
			b.Fatalf("event=%#v err=%v", event, err)
		}
	}
}
