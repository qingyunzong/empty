package hzcodec

import (
	"errors"
	"testing"
	"time"
)

// retainedBytes reports the capacity of every buffer the Decoder retains.
func retainedBytes(d *Decoder) int {
	return cap(d.raw) + cap(d.off)*4 + cap(d.flg)*2
}

// TestMemoryBound verifies that the single accumulation buffer never exceeds
// the configured MaxMessageSize and that adversarial traffic cannot make the
// decoder grow without limit.
func TestMemoryBound(t *testing.T) {
	const max = 4096
	d, err := NewDecoder(WithMaxMessageSize(max))
	if err != nil {
		t.Fatal(err)
	}
	if retainedBytes(d) != 0 {
		t.Fatalf("fresh decoder retains %d bytes", retainedBytes(d))
	}

	// Stream many maximum-sized single-frame messages, fed one byte at a time.
	payload := make([]byte, max-HeaderLen)
	wire := rawFrameBytes(uint32(max), FlagUnfragmented|FlagFinal, payload)
	for repeat := 0; repeat < 8; repeat++ {
		for i := range wire {
			msgs, _, err := d.Write(wire[i : i+1])
			if err != nil {
				t.Fatalf("repeat %d byte %d: %v", repeat, i, err)
			}
			if cap(d.raw) > max {
				t.Fatalf("raw cap %d exceeds limit %d", cap(d.raw), max)
			}
			_ = msgs
		}
		if cap(d.raw) > max || retainedBytes(d) > max*2 {
			t.Fatalf("post-message retention raw=%d total=%d", cap(d.raw), retainedBytes(d))
		}
	}

	// A partially fed frame still cannot exceed the cap, even if the declared
	// frame length itself is legal.
	d.Reset()
	big := rawFrameBytes(uint32(max), FlagUnfragmented, payload)
	if _, _, err := d.Write(big); err != nil {
		t.Fatal(err)
	}
	if cap(d.raw) != max {
		t.Fatalf("raw cap %d want exactly %d", cap(d.raw), max)
	}
	// Further bytes without frame progress must be rejected, not buffered.
	if _, _, err := d.Write(make([]byte, 16)); !errors.Is(err, ErrMessageSize) {
		t.Fatalf("err = %v want ErrMessageSize", err)
	}
}

// TestMemoryBoundDefault documents the default 4 MiB working-memory ceiling.
func TestMemoryBoundDefault(t *testing.T) {
	d, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}
	// Feed a near-limit legal frame and confirm the retained buffer is capped
	// at exactly the default message size.
	payload := make([]byte, DefaultMaxMessageSize-HeaderLen)
	wire := rawFrameBytes(DefaultMaxMessageSize, FlagUnfragmented, payload)
	if _, _, err := d.Write(wire); err != nil {
		t.Fatal(err)
	}
	if cap(d.raw) != DefaultMaxMessageSize {
		t.Fatalf("raw cap %d want %d", cap(d.raw), DefaultMaxMessageSize)
	}
}

// mixedStream builds a stream of small mixed frames: unfragmented singles,
// fragmented payloads and nested begin/end groups.
func mixedStream(messages int) ([]byte, int) {
	var stream []byte
	frames := 0
	templates := []Message{
		{NewFrame(FlagUnfragmented|FlagFinal, []byte("ping"))},
		{
			NewFrame(FlagUnfragmented, []byte("h")),
			NewFrame(0, []byte("p1")),
			NewFrame(FlagFinal, []byte("p2")),
		},
		{
			NewFrame(FlagUnfragmented, []byte("g")),
			BeginFrame(),
			NewFrame(0, []byte("x")),
			EndFrame(),
			NewFrame(FlagFinal, []byte("y")),
		},
	}
	for i := 0; i < messages; i++ {
		m := templates[i%len(templates)]
		b, err := EncodeMessage(m)
		if err != nil {
			panic(err)
		}
		stream = append(stream, b...)
		frames += len(m)
	}
	return stream, frames
}

// BenchmarkDecodeMixed measures sustained decode throughput on a continuous
// mixed frame stream, feeding reasonably sized chunks as a proxy would.
func BenchmarkDecodeMixed(b *testing.B) {
	stream, frames := mixedStream(2000)
	d, err := NewDecoder()
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()

	totalFrames := 0
	for i := 0; i < b.N; i++ {
		// Reuse the decoder across iterations; each stream ends on a final
		// frame, so internal state is naturally empty afterwards.
		_, n, err := d.Write(stream)
		if err != nil || n != len(stream) {
			b.Fatalf("decode: %v n=%d/%d", err, n, len(stream))
		}
		totalFrames += frames
	}
	b.StopTimer()
	_ = totalFrames
}

// BenchmarkDecodeByteWorstCase measures the slowest feeding pattern.
func BenchmarkDecodeByteWorstCase(b *testing.B) {
	stream, _ := mixedStream(500)
	d, err := NewDecoder()
	if err != nil {
		b.Fatal(err)
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		for j := range stream {
			if _, _, err := d.Write(stream[j : j+1]); err != nil {
				b.Fatal(err)
			}
		}
	}
}

// BenchmarkEncode measures encoder throughput for comparison.
func BenchmarkEncode(b *testing.B) {
	m := Message{
		NewFrame(FlagUnfragmented, []byte("h")),
		NewFrame(0, []byte("p1")),
		NewFrame(FlagFinal, []byte("p2")),
	}
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		if _, err := EncodeMessage(m); err != nil {
			b.Fatal(err)
		}
	}
}

// TestDecodeThroughputGate enforces the acceptance target of 250k frames/s on
// a single core for the continuous mixed-frame stream. It is intentionally
// tolerant of short mode (-short) and slow CI machines.
func TestDecodeThroughputGate(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput gate skipped in short mode")
	}
	if raceEnabled {
		t.Skip("throughput gate skipped under -race (instrumentation dominates cost)")
	}
	stream, frames := mixedStream(2000)
	d, err := NewDecoder()
	if err != nil {
		t.Fatal(err)
	}

	// Warm up.
	if _, _, err := d.Write(stream); err != nil {
		t.Fatal(err)
	}

	const targetFPS = 250_000
	const rounds = 20
	start := time.Now()
	for i := 0; i < rounds; i++ {
		msgs, n, err := d.Write(stream)
		if err != nil || n != len(stream) {
			t.Fatalf("round %d: %v", i, err)
		}
		if len(msgs) != 2000 {
			t.Fatalf("messages %d", len(msgs))
		}
	}
	elapsed := time.Since(start)
	fps := float64(frames*rounds) / (float64(elapsed) / 1e9)
	t.Logf("decode throughput: %.0f frames/s (%d frames in %dms)", fps, frames*rounds, elapsed.Milliseconds())
	if fps < targetFPS {
		t.Fatalf("throughput %.0f frames/s below target %d", fps, targetFPS)
	}
}
