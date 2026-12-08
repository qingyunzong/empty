package pgwire

import (
	"bytes"
	"testing"
)

func makeBenchStream(n int, payloadSize int) []byte {
	payload := bytes.Repeat([]byte{'a'}, payloadSize)
	var buf bytes.Buffer
	for i := 0; i < n; i++ {
		buf.Write(labeledFrame(nil, TagDataRow, payload))
	}
	return buf.Bytes()
}

// BenchmarkDecoderOneShot measures raw frame scanning throughput with the
// whole stream delivered in a single Write (zero-copy fast path).
func BenchmarkDecoderOneShot(b *testing.B) {
	stream := makeBenchStream(4096, 64)
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		var s Stream
		s.Phase = PhaseNormal
		if err := s.Write(stream); err != nil {
			b.Fatal(err)
		}
		var frames int
		for s.Scan() {
			if err := s.Err(); err != nil {
				break
			}
			frames++
		}
		if frames != 4096 {
			b.Fatalf("frames=%d", frames)
		}
	}
}

// BenchmarkStreamSmallFrames stresses many tiny frames per Write.
func BenchmarkStreamSmallFrames(b *testing.B) {
	stream := makeBenchStream(16384, 8)
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		var s Stream
		s.Phase = PhaseNormal
		if err := s.Write(stream); err != nil {
			b.Fatal(err)
		}
		var frames int
		for s.Scan() {
			if s.Err() != nil {
				b.Fatal(s.Err())
			}
			frames++
		}
		if frames != 16384 {
			b.Fatalf("frames=%d", frames)
		}
	}
}

// BenchmarkDecoderChunked measures realistic 64 KiB socket reads, including
// cross-chunk buffering and tail copies.
func BenchmarkDecoderChunked(b *testing.B) {
	stream := makeBenchStream(8192, 64)
	const chunk = 64 * 1024
	b.SetBytes(int64(len(stream)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		var s Stream
		s.Phase = PhaseNormal
		var frames int
		for pos := 0; pos < len(stream); pos += chunk {
			end := pos + chunk
			if end > len(stream) {
				end = len(stream)
			}
			if err := s.Write(stream[pos:end]); err != nil {
				b.Fatal(err)
			}
			for s.Scan() {
				if err := s.Err(); err != nil {
					break
				}
				frames++
			}
		}
		if frames != 8192 {
			b.Fatalf("frames=%d", frames)
		}
	}
}

func BenchmarkEncoderLabeled(b *testing.B) {
	e := &Encoder{}
	payload := bytes.Repeat([]byte{'a'}, 64)
	b.SetBytes(int64(5 + len(payload)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := e.Labeled(TagDataRow, payload); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkEncoderLargeFrame measures pure byte-copy throughput on a
// realistically sized frame, where per-call allocation is amortized.
func BenchmarkEncoderLargeFrame(b *testing.B) {
	e := &Encoder{}
	payload := bytes.Repeat([]byte{'a'}, 64*1024)
	b.SetBytes(int64(5 + len(payload)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := e.Labeled(TagCopyData, payload); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkRoundTrip encodes then scans frames back, end to end.
func BenchmarkRoundTrip(b *testing.B) {
	e := &Encoder{}
	payload := bytes.Repeat([]byte{'a'}, 128)
	raw, err := e.Labeled(TagCopyData, payload)
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(raw)))
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		var s Stream
		s.Phase = PhaseNormal
		if err := s.Write(raw); err != nil {
			b.Fatal(err)
		}
		if !s.Scan() || s.Err() != nil {
			b.Fatal("scan failed")
		}
	}
}
