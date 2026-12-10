package smbd

import (
	"runtime"
	"testing"
	"time"
)

// perfStream builds a large mixed stream of small frames for throughput
// measurements.
func perfStream(t testing.TB, frames int) []byte {
	t.Helper()
	stream := mustMarshal(t, validRequest())
	payload := []byte("smb-direct-audit-payload")
	for i := 0; i < frames; i++ {
		dt := &DataTransfer{CreditsRequested: 2, CreditsGranted: 1}
		if i%3 != 0 {
			dt.Data = payload
		}
		stream = append(stream, mustMarshal(t, dt)...)
	}
	return stream
}

// TestSingleCoreThroughput asserts that a single core decodes a mixed
// stream at well above 250k frames per second.
func TestSingleCoreThroughput(t *testing.T) {
	defer runtime.GOMAXPROCS(runtime.GOMAXPROCS(1))
	const frames = 500_000
	stream := perfStream(t, frames)

	d := NewDecoder(RoleInitiator)
	start := time.Now()
	const chunk = 1 << 16
	total := 0
	for off := 0; off < len(stream); off += chunk {
		end := off + chunk
		if end > len(stream) {
			end = len(stream)
		}
		fs, err := d.Feed(stream[off:end])
		if err != nil {
			t.Fatalf("Feed: %v", err)
		}
		total += len(fs)
	}
	elapsed := time.Since(start)
	if total != frames+1 {
		t.Fatalf("decoded %d frames, want %d", total, frames+1)
	}
	fps := float64(total) / elapsed.Seconds()
	t.Logf("single-core throughput: %.0f frames/s (%d frames in %v)", fps, total, elapsed)
	if fps < 250_000 {
		t.Fatalf("throughput %.0f frames/s below required 250000", fps)
	}
}

func BenchmarkDecoderMixedStream(b *testing.B) {
	stream := perfStream(b, 1024)
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d := NewDecoder(RoleInitiator)
		if _, err := d.Feed(stream); err != nil {
			b.Fatalf("Feed: %v", err)
		}
	}
}

func BenchmarkDecoderDataTransfer(b *testing.B) {
	dt := &DataTransfer{CreditsRequested: 2, CreditsGranted: 1, Data: []byte("payload")}
	frame := mustMarshal(b, dt)
	stream := mustMarshal(b, validRequest())
	for len(stream) < 1<<20 {
		stream = append(stream, frame...)
	}
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		d := NewDecoder(RoleInitiator)
		if _, err := d.Feed(stream); err != nil {
			b.Fatalf("Feed: %v", err)
		}
	}
}
