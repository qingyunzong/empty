package rtr

import (
	"bytes"
	"testing"
)

func BenchmarkDecodeMixedStream(b *testing.B) {
	wire, frames := buildMixedStream(b)
	stream := bytes.Repeat(wire, 256)
	wantFrames := int64(len(frames) * 256)

	b.ReportAllocs()
	b.SetBytes(int64(len(stream)) / wantFrames)
	b.ResetTimer()

	var decoded int64
	for i := 0; i < b.N; i++ {
		d, err := NewDecoder(bytes.NewReader(stream))
		if err != nil {
			b.Fatal(err)
		}
		decoded = 0
		for {
			p, err := d.Next()
			if err != nil {
				break
			}
			_ = p
			decoded++
		}
		if decoded != wantFrames {
			b.Fatalf("decoded %d frames, want %d", decoded, wantFrames)
		}
	}
	b.StopTimer()
	b.ReportMetric(float64(decoded)*float64(b.N)/b.Elapsed().Seconds(), "frames/s")
}

func BenchmarkDecodeFrame(b *testing.B) {
	wire, _ := buildMixedStream(b)
	b.ReportAllocs()
	b.ResetTimer()
	var sink PDU
	for i := 0; i < b.N; i++ {
		pos := 0
		for pos < len(wire) {
			p, n, err := DecodeFrame(wire[pos:])
			if err != nil {
				b.Fatal(err)
			}
			sink = p
			pos += n
		}
	}
	_ = sink
}

func BenchmarkEncode(b *testing.B) {
	pdus := samplePDUs()
	b.ReportAllocs()
	var sink byte
	for i := 0; i < b.N; i++ {
		for _, p := range pdus {
			wire, err := Encode(p)
			if err != nil {
				b.Fatal(err)
			}
			sink ^= wire[0]
		}
	}
	_ = sink
}
