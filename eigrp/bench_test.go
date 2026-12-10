package eigrp

import (
	"testing"
	"time"
)

// mixedStream builds a long mixed route stream used by the throughput
// checks. Frames cycle through every supported TLV family.
func mixedStream(frames int) []byte {
	builders := validStream()
	var out []byte
	for i := 0; i < frames; i++ {
		out = append(out, builders[i%len(builders)]...)
	}
	return out
}

func BenchmarkUnmarshalMixed(b *testing.B) {
	stream := mixedStream(1024)
	frames := splitFrames(stream)
	b.SetBytes(int64(len(stream) / len(frames)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		frame := frames[i%len(frames)]
		pkt, err := Unmarshal(frame)
		if err != nil {
			b.Fatal(err)
		}
		if _, err := pkt.Marshal(); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkStreamDecoderMixed(b *testing.B) {
	stream := mixedStream(2048)
	frameCount := len(splitFrames(stream))
	d := NewDecoder()
	b.SetBytes(int64(len(stream) / frameCount))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d.Reset()
		if _, err := d.Write(stream); err != nil {
			b.Fatal(err)
		}
		got := 0
		for {
			pkt, err := d.Next()
			if err != nil {
				break
			}
			if pkt == nil {
				b.Fatal("nil packet without error")
			}
			got++
		}
		if got != frameCount {
			b.Fatalf("decoded %d of %d frames", got, frameCount)
		}
	}
}

func BenchmarkChecksum(b *testing.B) {
	frame := mixedStream(1)
	b.SetBytes(int64(len(frame)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_ = checksum(frame)
	}
}

// TestThroughput enforces the 250k frames/second single-core requirement
// for continuous mixed-route-stream decoding.
func TestThroughput(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput check skipped in short mode")
	}
	if raceEnabled {
		t.Skip("timing target measured without the race detector's instrumentation")
	}
	const frames = 20000
	stream := mixedStream(frames)
	d := NewDecoder()

	// Warm up allocator/caches so the timed run is steady-state.
	d.Reset()
	_, _ = d.Write(stream)
	for {
		if _, err := d.Next(); err != nil {
			break
		}
	}

	d.Reset()
	start := time.Now()
	if _, err := d.Write(stream); err != nil {
		t.Fatal(err)
	}
	decoded := 0
	for {
		pkt, err := d.Next()
		if err != nil {
			break
		}
		if pkt == nil {
			t.Fatal("nil packet without error")
		}
		decoded++
	}
	elapsed := time.Since(start)
	if decoded != frames {
		t.Fatalf("decoded %d of %d frames", decoded, frames)
	}

	seconds := elapsed.Seconds()
	fps := float64(decoded) / seconds
	t.Logf("decoded %d frames in %.4fs = %.0f frames/sec", decoded, seconds, fps)
	if fps < 250000 {
		t.Fatalf("throughput %.0f fps below 250000 fps requirement", fps)
	}
}

// splitFrames recovers individual frames by re-walking length fields.
func splitFrames(stream []byte) [][]byte {
	var out [][]byte
	d := NewDecoder()
	if _, err := d.Write(stream); err != nil {
		panic(err)
	}
	pos := 0
	for len(stream) > 0 {
		pkt, err := d.Next()
		if err != nil {
			panic("benchmark stream framing error")
		}
		raw, err := pkt.Marshal()
		if err != nil {
			panic(err)
		}
		out = append(out, raw)
		pos += len(raw)
		stream = stream[len(raw):]
	}
	_ = pos
	return out
}
