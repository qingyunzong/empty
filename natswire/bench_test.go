package natswire

import (
	"testing"
	"time"
)

func nanotime() int64 { return time.Now().UnixNano() }

// BenchmarkDecodeMixedStream measures steady-state parsing of a stream
// containing every operation, with payload slices consumed without copying.
func BenchmarkDecodeMixedStream(b *testing.B) {
	stream := buildMixedStream(b, 2000)
	frameCount := countFrames(b, stream)

	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		dec := newDecoder(DefaultConfig())
		got := 0
		if err := dec.Feed(stream, func(*Message) { got++ }); err != nil {
			b.Fatalf("feed: %v", err)
		}
		if got != frameCount {
			b.Fatalf("decoded %d frames, want %d", got, frameCount)
		}
	}
}

// BenchmarkDecodeByteWorstCase forces the tightest possible chunking to
// expose per-byte overhead while retaining the same output.
func BenchmarkDecodeByteWorstCase(b *testing.B) {
	stream := buildMixedStream(b, 200)
	frameCount := countFrames(b, stream)

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		dec := newDecoder(DefaultConfig())
		got := 0
		for _, c := range stream {
			if err := dec.Feed([]byte{c}, func(*Message) { got++ }); err != nil {
				b.Fatalf("feed: %v", err)
			}
		}
		if got != frameCount {
			b.Fatalf("decoded %d frames, want %d", got, frameCount)
		}
	}
}

func BenchmarkRoundTripPing(b *testing.B) {
	wire := []byte("PING\r\n")
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		dec := newDecoder(DefaultConfig())
		if err := dec.Feed(wire, func(m *Message) {
			if m.Op != OpPing {
				b.Fatalf("got %s", m.Op)
			}
		}); err != nil {
			b.Fatalf("feed: %v", err)
		}
	}
}

func countFrames(tb testing.TB, stream []byte) int {
	tb.Helper()
	dec := newDecoder(DefaultConfig())
	count := 0
	if err := dec.Feed(stream, func(*Message) { count++ }); err != nil {
		tb.Fatalf("count frames: %v", err)
	}
	return count
}

// TestThroughputFloor asserts the acceptance target of 250k frames/s on a
// single core for the mixed stream. It is skipped under -race and -short
// because instrumentation changes the timing budget, not the correctness.
func TestThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip("performance floor skipped in short mode")
	}
	stream := buildMixedStream(t, 4000)
	frameCount := countFrames(t, stream)

	dec := newDecoder(DefaultConfig())
	// Warm up allocator and branch predictors.
	for i := 0; i < 20; i++ {
		dec.Reset()
		if err := dec.Feed(stream, func(*Message) {}); err != nil {
			t.Fatalf("warmup: %v", err)
		}
	}

	const targetFrames = 300_000
	start := nanotime()
	produced := 0
	for produced < targetFrames {
		dec.Reset()
		if err := dec.Feed(stream, func(*Message) { produced++ }); err != nil {
			t.Fatalf("feed: %v", err)
		}
	}
	elapsed := nanotime() - start
	fps := float64(produced) / (float64(elapsed) / 1e9)
	t.Logf("decoded %d frames in %d ns: %.0f frames/s", produced, elapsed, fps)
	if fps < 250_000 {
		t.Fatalf("throughput %.0f frames/s below 250000 floor", fps)
	}
	if produced%frameCount != 0 {
		t.Fatalf("produced %d is not a multiple of %d", produced, frameCount)
	}
}
