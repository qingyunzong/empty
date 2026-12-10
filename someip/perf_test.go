package someip

import (
	"bytes"
	"runtime"
	"testing"
	"time"
)

// buildPerfStream builds a mixed stream of plain notifications and TP
// sessions and returns it with the number of frames it contains.
func buildPerfStream(t testing.TB, frames int) []byte {
	t.Helper()
	var stream []byte
	payload := bytes.Repeat([]byte{0x5A}, 192)
	tpFrames, err := MarshalTP(tpMessage(payload), 64) // 3 segments
	if err != nil {
		t.Fatalf("MarshalTP: %v", err)
	}
	n := 0
	req := uint32(1)
	for n < frames {
		for i := 0; i < 7 && n < frames; i++ {
			b, _ := Marshal(notif(0x9000+uint32(i%8), bytes.Repeat([]byte{byte(i)}, 48)))
			stream = append(stream, b...)
			n++
		}
		for _, f := range tpFrames {
			if n >= frames {
				break
			}
			// Distinct session per round to force real reassembly.
			b := append([]byte(nil), f...)
			b[8] = byte(req >> 8)
			b[9] = byte(req)
			stream = append(stream, b...)
			n++
		}
		req++
	}
	return stream
}

// TestSingleCoreThroughput verifies that a single core decodes a
// continuous mixed stream at more than 200k frames per second.
func TestSingleCoreThroughput(t *testing.T) {
	defer runtime.GOMAXPROCS(runtime.GOMAXPROCS(1))

	const frames = 300_000
	stream := buildPerfStream(t, frames)

	const chunk = 64 << 10
	// Warm-up pass on a separate decoder.
	warm := NewDecoder()
	for pos := 0; pos < len(stream); pos += chunk {
		end := pos + chunk
		if end > len(stream) {
			end = len(stream)
		}
		if _, err := warm.Feed(stream[pos:end]); err != nil {
			t.Fatalf("warm-up: %v", err)
		}
	}

	d := NewDecoder()
	start := time.Now()
	totalMsgs := 0
	for pos := 0; pos < len(stream); pos += chunk {
		end := pos + chunk
		if end > len(stream) {
			end = len(stream)
		}
		msgs, err := d.Feed(stream[pos:end])
		if err != nil {
			t.Fatalf("Feed: %v", err)
		}
		totalMsgs += len(msgs)
	}
	elapsed := time.Since(start)

	gotFrames := d.Stats().Frames
	if gotFrames != frames {
		t.Fatalf("decoded %d frames, want %d", gotFrames, frames)
	}
	if totalMsgs == 0 {
		t.Fatal("no messages decoded")
	}
	fps := float64(frames) / elapsed.Seconds()
	t.Logf("single-core throughput: %.0f frames/s (%d frames in %v, %d messages)",
		fps, frames, elapsed.Round(time.Millisecond), totalMsgs)
	if fps < 200_000 {
		t.Fatalf("throughput %.0f frames/s below required 200000 frames/s", fps)
	}
}

func BenchmarkDecodeMixed(b *testing.B) {
	stream := buildPerfStream(b, 10_000)
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d := NewDecoder()
		if _, err := d.Feed(stream); err != nil {
			b.Fatalf("Feed: %v", err)
		}
	}
}

func BenchmarkDecodeSmallFrames(b *testing.B) {
	frame, _ := Marshal(notif(0x1234, bytes.Repeat([]byte{1}, 32)))
	stream := bytes.Repeat(frame, 1000)
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d := NewDecoder()
		if _, err := d.Feed(stream); err != nil {
			b.Fatalf("Feed: %v", err)
		}
	}
}
