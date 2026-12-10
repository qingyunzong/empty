package bmp_test

import (
	"bytes"
	"testing"
	"time"

	"prescreen.local/ps-6b62ba2d85/bmp"
)

func benchmarkMixedStream(b *testing.B, repetitions int) ([]byte, int) {
	b.Helper()
	frames := encodedMixedFrames(b)
	var stream []byte
	frameCount := 0
	for repetition := 0; repetition < repetitions; repetition++ {
		for _, frame := range frames {
			stream = append(stream, frame...)
			frameCount++
		}
	}
	return stream, frameCount
}

// BenchmarkDecoderMixedStream measures continuous parsing of all supported
// BMP message kinds. The custom frames/s metric is the acceptance throughput.
func BenchmarkDecoderMixedStream(b *testing.B) {
	stream, frameCount := benchmarkMixedStream(b, 128)
	b.SetBytes(int64(len(stream)))

	b.ResetTimer()
	start := time.Now()
	for iteration := 0; iteration < b.N; iteration++ {
		result := decodeAll(bytes.NewReader(stream))
		if result.Code != "" {
			b.Fatalf("benchmark stream rejected: %s", result.Err)
		}
		if len(result.Messages) != frameCount {
			b.Fatalf("decoded %d frames, want %d", len(result.Messages), frameCount)
		}
	}
	elapsed := time.Since(start)
	b.ReportMetric(float64(frameCount*b.N)/elapsed.Seconds(), "frames/s")
}

// BenchmarkParseMixedFrames measures direct single-frame decoding.
func BenchmarkParseMixedFrames(b *testing.B) {
	frames := encodedMixedFrames(b)
	b.ReportMetric(float64(len(frames)), "frames/op")
	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		frame := frames[iteration%len(frames)]
		if _, err := bmp.ParseMessage(frame); err != nil {
			b.Fatalf("ParseMessage failed: %v", err)
		}
	}
}

// BenchmarkDecoderByteAtATime measures the worst reader fragmentation pattern.
func BenchmarkDecoderByteAtATime(b *testing.B) {
	stream, frameCount := benchmarkMixedStream(b, 16)
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		result := decodeAll(&byteAtReader{data: stream})
		if result.Code != "" {
			b.Fatalf("byte-stream rejected: %s", result.Err)
		}
		if len(result.Messages) != frameCount {
			b.Fatalf("decoded %d frames, want %d", len(result.Messages), frameCount)
		}
	}
}
