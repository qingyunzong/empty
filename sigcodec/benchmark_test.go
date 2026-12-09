package sigcodec_test

import (
	"bytes"
	"testing"
	"time"

	"prescreen.local/ps-05c3ec85e2/sigcodec"
)

func benchmarkMGCPStream(copies int) []byte {
	frames := [][]byte{
		[]byte(mgcpRequest),
		[]byte(mgcpResponse),
		[]byte(mgcpWithSDP),
		[]byte(mgcpFinalResponse),
	}
	var stream bytes.Buffer
	for i := 0; i < copies; i++ {
		for _, frame := range frames {
			stream.Write(frame)
		}
	}
	return stream.Bytes()
}

func benchmarkMegacoStream(copies int) []byte {
	frames := [][]byte{
		[]byte(megacoRequest),
		[]byte(megacoReply),
		[]byte(megacoStringBraces),
	}
	var stream bytes.Buffer
	for i := 0; i < copies; i++ {
		for _, frame := range frames {
			stream.Write(frame)
		}
	}
	return stream.Bytes()
}

// cyclicReader repeats a finite byte stream forever. It lets a benchmark use one
// long-lived Decoder, matching an audit proxy connection rather than paying
// decoder/4 MiB buffer setup for every benchmark iteration.
type cyclicReader struct {
	data []byte
	pos  int
}

func (r *cyclicReader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	total := 0
	for total < len(p) {
		if r.pos >= len(r.data) {
			r.pos = 0
		}
		n := copy(p[total:], r.data[r.pos:])
		total += n
		r.pos += n
	}
	return total, nil
}

func benchmarkDecoderFramesPerSecond(b *testing.B, stream []byte) {
	b.Helper()
	decoder := sigcodec.NewDecoder(&cyclicReader{data: stream})
	b.ReportAllocs()
	b.ResetTimer()
	start := time.Now()

	for i := 0; i < b.N; i++ {
		frame, err := decoder.Next()
		if err != nil {
			b.Fatalf("decode frame %d: %v", i, err)
		}
		if frame == nil || len(frame.Raw) == 0 {
			b.Fatalf("frame %d is empty", i)
		}
	}

	b.StopTimer()
	b.ReportMetric(float64(b.N)/time.Since(start).Seconds(), "frames/s")
}

func BenchmarkDecoder_MGCP(b *testing.B) {
	benchmarkDecoderFramesPerSecond(b, benchmarkMGCPStream(64))
}

func BenchmarkDecoder_Megaco(b *testing.B) {
	benchmarkDecoderFramesPerSecond(b, benchmarkMegacoStream(64))
}

func BenchmarkDecoder_Mixed(b *testing.B) {
	frames := sampleFrames()
	var repeated bytes.Buffer
	for i := 0; i < 64; i++ {
		for _, frame := range frames {
			repeated.Write(frame)
		}
	}
	benchmarkDecoderFramesPerSecond(b, repeated.Bytes())
}

func BenchmarkParseFrame_MGCP(b *testing.B) {
	raw := []byte(mgcpRequest)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := sigcodec.ParseFrame(raw); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkParseFrame_Megaco(b *testing.B) {
	raw := []byte(megacoRequest)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := sigcodec.ParseFrame(raw); err != nil {
			b.Fatal(err)
		}
	}
}
