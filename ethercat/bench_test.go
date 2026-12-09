package ethercat

import (
	"io"
	"testing"
)

func BenchmarkDecodeFrame(b *testing.B) {
	datagrams := make([]Datagram, 32)
	for i := range datagrams {
		datagrams[i] = Datagram{
			Command: Command(CmdLRD),
			Index:   uint8(i),
			Address: uint32(i * 16),
			Data:    make([]byte, 16),
			WKC:     1,
		}
	}
	wire, err := EncodeFrame(nil, datagrams)
	if err != nil {
		b.Fatal(err)
	}
	// Pre-sized destination mirrors a long-running audit loop that reuses
	// one allocation across frames.
	out := make([]Datagram, 0, 256)

	b.ReportAllocs()
	b.SetBytes(int64(len(datagrams))) // one "unit" = one datagram
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		got, err := DecodeFrameInto(wire, out[:0], Policy{})
		if err != nil {
			b.Fatal(err)
		}
		if len(got) != len(datagrams) {
			b.Fatalf("decoded %d", len(got))
		}
	}
}

func BenchmarkStreamDecode(b *testing.B) {
	datagrams := make([]Datagram, 32)
	for i := range datagrams {
		datagrams[i] = Datagram{
			Command: CmdLRD,
			Index:   uint8(i),
			Address: uint32(i * 16),
			Data:    make([]byte, 16),
			WKC:     1,
		}
	}
	wire, err := EncodeFrame(nil, datagrams)
	if err != nil {
		b.Fatal(err)
	}

	b.ReportAllocs()
	b.SetBytes(int64(len(datagrams))) // one unit = one datagram
	b.ResetTimer()
	src := &repeatReader{data: wire}
	dec := NewStreamDecoder(src)
	var d Datagram
	for i := 0; i < b.N; i++ {
		src.Reset()
		dec.Reset(src)
		var n int
		for dec.Next(&d) {
			n++
		}
		if n != len(datagrams) {
			b.Fatalf("decoded %d: %v", n, dec.Err())
		}
	}
}

type repeatReader struct {
	data []byte
	pos  int
}

func (r *repeatReader) Reset() { r.pos = 0 }
func (r *repeatReader) Read(p []byte) (int, error) {
	if r.pos >= len(r.data) {
		return 0, io.EOF
	}
	n := copy(p, r.data[r.pos:])
	r.pos += n
	return n, nil
}
