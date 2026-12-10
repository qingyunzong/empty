package quicwire

import (
	"bytes"
	"testing"
)

func benchmarkPacket() []byte {
	frames := []Frame{
		PaddingFrame{},
		PingFrame{},
		&ResetStreamFrame{StreamID: 4, AppCode: 1, FinalSize: 4096},
		&StopSendingFrame{StreamID: 8, AppCode: 2},
		&AckFrame{LargestAcked: 1200, FirstAckRange: 12, Ranges: []AckRange{{End: 100, AckRange: 4}}},
		&CryptoFrame{Offset: 64, Data: bytes.Repeat([]byte{0xab}, 32)},
		&NewTokenFrame{Token: []byte("token-bytes")},
		&StreamFrame{StreamID: 16, Offset: 256, Data: bytes.Repeat([]byte{0xcd}, 64), Fin: true, LenPresent: true, OffsetPresent: true},
		&MaxDataFrame{MaximumData: 1 << 40},
		&MaxStreamDataFrame{StreamID: 16, MaximumData: 1 << 32},
		&MaxStreamsFrame{MaximumStreams: 100, Bidi: true},
		&DataBlockedFrame{MaximumData: 4096},
		&StreamDataBlockedFrame{StreamID: 16, MaximumData: 8192},
		&StreamsBlockedFrame{MaximumStreams: 50, Bidi: false},
		&NewConnectionIDFrame{Sequence: 2, ConnectionID: []byte{1, 2, 3, 4, 5, 6, 7, 8}},
		&RetireConnectionIDFrame{Sequence: 1},
		&PathChallengeFrame{Data: [8]byte{1, 2, 3, 4, 5, 6, 7, 8}},
		&PathResponseFrame{Data: [8]byte{8, 7, 6, 5, 4, 3, 2, 1}},
		&ConnectionCloseFrame{Application: false, Code: 11, FrameType: TypeStream, Reason: []byte("closed")},
		HandshakeDoneFrame{},
	}
	var packet []byte
	for _, f := range frames {
		var err error
		packet, err = AppendFrame(packet, f)
		if err != nil {
			panic(err)
		}
	}
	return packet
}

// BenchmarkParsePacket measures pure in-memory frame decoding, the hot path
// for packet processing.
func BenchmarkParsePacket(b *testing.B) {
	packet := benchmarkPacket()
	b.ReportAllocs()
	b.SetBytes(int64(len(packet)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		rest := packet
		frames := 0
		for len(rest) > 0 {
			f, n, err := ParseFrame(rest)
			if err != nil {
				b.Fatal(err)
			}
			if f == nil {
				b.Fatal("nil frame")
			}
			rest = rest[n:]
			frames++
		}
		if frames != 20 {
			b.Fatalf("decoded %d frames", frames)
		}
	}
}

// BenchmarkStreamReader measures fragmented streaming decode (step=3 bytes),
// which includes buffer management overhead.
func BenchmarkStreamReader(b *testing.B) {
	packet := benchmarkPacket()
	b.ReportAllocs()
	b.SetBytes(int64(len(packet)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		r := NewStreamReader(&slowReader{data: packet, step: 3})
		frames := 0
		for {
			f, _, err := r.ReadFrame()
			if err != nil {
				break
			}
			if f == nil {
				b.Fatal("nil frame")
			}
			frames++
		}
		if frames != 20 {
			b.Fatalf("decoded %d frames", frames)
		}
	}
}

// BenchmarkStreamReaderBytes measures the reader against a bytes.Reader,
// i.e. real socket-like reads without the test's one-byte slowReader overhead.
func BenchmarkStreamReaderBytes(b *testing.B) {
	packet := benchmarkPacket()
	b.ReportAllocs()
	b.SetBytes(int64(len(packet)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		r := NewStreamReader(bytes.NewReader(packet))
		frames := 0
		for {
			f, _, err := r.ReadFrame()
			if err != nil {
				break
			}
			if f == nil {
				b.Fatal("nil frame")
			}
			frames++
		}
		if frames != 20 {
			b.Fatalf("decoded %d frames", frames)
		}
	}
}

func BenchmarkAppendFrames(b *testing.B) {
	frames := []Frame{
		PingFrame{},
		&MaxDataFrame{MaximumData: 1 << 40},
		&StreamFrame{StreamID: 16, Data: bytes.Repeat([]byte{1}, 64), Fin: true, LenPresent: true},
		&AckFrame{LargestAcked: 999, FirstAckRange: 9},
	}
	buf := make([]byte, 0, 256)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		buf = buf[:0]
		var err error
		for _, f := range frames {
			buf, err = AppendFrame(buf, f)
			if err != nil {
				b.Fatal(err)
			}
		}
	}
}

func BenchmarkReadVarInt(b *testing.B) {
	enc, _ := AppendVarInt(nil, 151288)
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		v, _, err := ReadVarInt(enc)
		if err != nil || v != 151288 {
			b.Fatalf("v=%d err=%v", v, err)
		}
	}
}
