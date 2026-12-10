package framecodec

import (
	"bytes"
	"testing"
)

func BenchmarkDecodeFrameRelay(b *testing.B) {
	frameBytes, err := EncodeFrameRelaySNAP(0x123, [3]byte{0x00, 0x80, 0xC2}, 0x0001, bytes.Repeat([]byte{0xA5}, 64))
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(frameBytes)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := DecodeFrameRelay(frameBytes); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkDecodeAAL5(b *testing.B) {
	pduBytes, err := EncodeAAL5(bytes.Repeat([]byte{0x5A}, 64))
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(pduBytes)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := DecodeAAL5(pduBytes); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkStreamFrameRelayOneByteChunks(b *testing.B) {
	frameBytes, err := EncodeFrameRelay(1, 0xCC, bytes.Repeat([]byte{0xA5}, 64))
	if err != nil {
		b.Fatal(err)
	}
	stream := NewStreamDecoder()
	b.SetBytes(int64(len(frameBytes)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		for j := range frameBytes {
			if err := stream.Feed(frameBytes[j : j+1]); err != nil {
				b.Fatal(err)
			}
		}
		if _, err := stream.FinishFrameRelay(); err != nil {
			b.Fatal(err)
		}
	}
}
