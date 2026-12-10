package ptpv2_test

import (
	"testing"
	"time"

	"prescreen.local/ps-c827910a5b/ptpv2"
)

func feedStreamCount(decoder *ptpv2.StreamDecoder, stream []byte, chunkSize int) (int, error) {
	count := 0
	for len(stream) > 0 {
		length := chunkSize
		if length > len(stream) {
			length = len(stream)
		}
		messages, err := decoder.Feed(stream[:length])
		if err != nil {
			return count, err
		}
		count += len(messages)
		stream = stream[length:]
	}
	finished, err := decoder.Finish()
	count += len(finished)
	return count, err
}

// TestThroughputContract enforces the gateway acceptance target on a normal
// (non-race, non-short) test run. Benchmarks provide allocation and latency
// detail under `go test -bench`.
func TestThroughputContract(t *testing.T) {
	if testing.Short() || raceDetectorEnabled {
		t.Skip("throughput contract is measured in normal mode; use Benchmark* under -race for race overhead")
	}

	const frameCount = 200_000
	stream := buildMixedStream(frameCount)
	decoder := ptpv2.MustNewStreamDecoder()

	start := time.Now()
	count, err := feedStreamCount(decoder, stream, 64<<10)
	elapsed := time.Since(start)
	if err != nil {
		t.Fatalf("throughput stream failed: %v", err)
	}
	if count != frameCount {
		t.Fatalf("decoded %d frames, want %d", count, frameCount)
	}

	framesPerSecond := float64(count) / elapsed.Seconds()
	t.Logf("mixed stream throughput: %d frames in %s = %.0f frames/s (%.1f MiB/s)",
		count, elapsed, framesPerSecond, float64(len(stream))/elapsed.Seconds()/1024/1024)
	if framesPerSecond < 250_000 {
		t.Fatalf("throughput %.0f frames/s is below 250000 frames/s", framesPerSecond)
	}
}

func BenchmarkDecodeMixedFrames(b *testing.B) {
	frames := splitPTPFrames(b, buildMixedStream(20_000))
	b.ReportAllocs()
	b.ResetTimer()

	for iteration := 0; iteration < b.N; iteration++ {
		frame := frames[iteration%len(frames)]
		message, err := ptpv2.DecodeMessage(frame)
		if err != nil {
			b.Fatalf("DecodeMessage: %v", err)
		}
		if message == nil {
			b.Fatal("nil message")
		}
	}
}

func BenchmarkStreamMixedChunked(b *testing.B) {
	const frameCount = 50_000
	stream := buildMixedStream(frameCount)
	chunks := chunkFixed(stream, 32<<10)

	b.ReportAllocs()
	b.SetBytes(int64(len(stream)))
	b.ResetTimer()

	for iteration := 0; iteration < b.N; iteration++ {
		decoder := ptpv2.MustNewStreamDecoder()
		count := 0
		for _, chunk := range chunks {
			messages, err := decoder.Feed(chunk)
			if err != nil {
				b.Fatalf("Feed: %v", err)
			}
			count += len(messages)
		}
		finished, err := decoder.Finish()
		if err != nil {
			b.Fatalf("Finish: %v", err)
		}
		count += len(finished)
		if count != frameCount {
			b.Fatalf("decoded %d frames, want %d", count, frameCount)
		}
	}
}

func BenchmarkEncodeMixedFrames(b *testing.B) {
	stream := buildMixedStream(20_000)
	frames := splitPTPFrames(b, stream)
	messages := make([]*ptpv2.Message, 0, len(frames))
	for _, frame := range frames {
		message, err := ptpv2.DecodeMessage(frame)
		if err != nil {
			b.Fatal(err)
		}
		messages = append(messages, message)
	}

	b.ReportAllocs()
	b.ResetTimer()
	for iteration := 0; iteration < b.N; iteration++ {
		frame, err := ptpv2.EncodeMessage(messages[iteration%len(messages)])
		if err != nil {
			b.Fatalf("EncodeMessage: %v", err)
		}
		if len(frame) == 0 {
			b.Fatal("empty encoded frame")
		}
	}
}
