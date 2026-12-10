package lisp

import (
	"testing"
	"time"
)

// buildBenchmarkStream builds a long stream of mixed control frames and
// reports it together with the frame count.
func buildBenchmarkStream(tb testing.TB) ([]byte, int) {
	tb.Helper()
	templates := []Message{
		sampleMapRequest(2),
		sampleReply(),
		sampleRegister(),
		sampleNotify(true),
		sampleECM(sampleReply(), false),
	}
	const repetitions = 2000
	var stream []byte
	count := 0
	for rep := 0; rep < repetitions; rep++ {
		for _, m := range templates {
			w, err := Marshal(m)
			if err != nil {
				tb.Fatal(err)
			}
			stream = append(stream, w...)
			count++
		}
	}
	return stream, count
}

func BenchmarkDecodeMixedStream(b *testing.B) {
	stream, frames := buildBenchmarkStream(b)
	b.SetBytes(int64(len(stream) / frames))
	b.ReportAllocs()
	b.ResetTimer()
	for n := 0; n < b.N; n++ {
		d := NewDecoder(nil)
		if _, err := d.Write(stream); err != nil {
			b.Fatal(err)
		}
		decoded := 0
		for {
			m, err := d.Next()
			if err != nil {
				b.Fatal(err)
			}
			if m == nil {
				break
			}
			decoded++
		}
		if decoded != frames {
			b.Fatalf("decoded %d frames, want %d", decoded, frames)
		}
	}
}

func BenchmarkDecodeFrameOneShot(b *testing.B) {
	wire, _ := Marshal(sampleReply())
	b.ReportAllocs()
	b.ResetTimer()
	for n := 0; n < b.N; n++ {
		if _, err := DecodeFrame(wire); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkRoundTrip(b *testing.B) {
	msg := sampleReply()
	b.ReportAllocs()
	b.ResetTimer()
	for n := 0; n < b.N; n++ {
		wire, err := Marshal(msg)
		if err != nil {
			b.Fatal(err)
		}
		if _, err := DecodeFrame(wire); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkStreamingByteWise(b *testing.B) {
	stream, frames := buildBenchmarkStream(b)
	b.ReportAllocs()
	b.ResetTimer()
	for n := 0; n < b.N; n++ {
		d := NewDecoder(nil)
		decoded := 0
		for i := 0; i < len(stream); {
			end := i + 1
			if _, err := d.Write(stream[i:end]); err != nil {
				b.Fatal(err)
			}
			i = end
			for {
				m, err := d.Next()
				if err != nil {
					b.Fatal(err)
				}
				if m == nil {
					break
				}
				decoded++
			}
		}
		if decoded != frames {
			b.Fatalf("decoded %d frames, want %d", decoded, frames)
		}
	}
}

// TestThroughputFloor guards the 200k frames/s requirement. It is a plain
// test (rather than a benchmark) so CI without -bench still enforces the SLO.
func TestThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip()
	}
	stream, frames := buildBenchmarkStream(t)
	d := NewDecoder(nil)
	if _, err := d.Write(stream); err != nil {
		t.Fatal(err)
	}
	start := time.Now()
	decoded := 0
	for {
		m, err := d.Next()
		if err != nil {
			t.Fatal(err)
		}
		if m == nil {
			break
		}
		decoded++
	}
	elapsed := time.Since(start)
	if decoded != frames {
		t.Fatalf("decoded %d frames, want %d", decoded, frames)
	}
	fps := float64(decoded) / elapsed.Seconds()
	t.Logf("decoded %d frames in %d ns => %.0f frames/s", decoded, elapsed, fps)
	if fps < 200000 {
		t.Fatalf("throughput %.0f frames/s below 200000 floor", fps)
	}
}
