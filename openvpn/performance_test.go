package openvpn

import (
	"bytes"
	"errors"
	"io"
	"testing"
	"time"
)

const performanceFrameCount = 100000

var performanceSession = testSessionID(0x50)
var performanceRemoteSession = testSessionID(0x60)

func buildPerformanceStream(t testing.TB) []byte {
	t.Helper()
	stream := make([]byte, 0, performanceFrameCount*32)
	for sequence := uint32(1); sequence <= performanceFrameCount; sequence++ {
		frame := &Frame{
			Opcode:          OpPControlV1,
			KeyID:           0,
			SessionID:       performanceSession,
			AckIDs:          []uint32{sequence},
			RemoteSessionID: performanceRemoteSession,
			ControlPacketID: sequence,
			Payload:         []byte("audit-payload"),
		}
		var err error
		stream, err = AppendTCPFrame(stream, frame)
		if err != nil {
			t.Fatalf("build performance frame %d: %v", sequence, err)
		}
	}
	return stream
}

func runPerformancePipeline(stream []byte, checker *ReplayChecker, key SessionKey) (int, error) {
	decoder := NewDecoder(bytes.NewReader(stream))
	count := 0
	for {
		frame, err := decoder.Next()
		if errors.Is(err, io.EOF) {
			return count, nil
		}
		if err != nil {
			return count, err
		}
		if err := checker.Check(key, uint64(frame.ControlPacketID)); err != nil {
			return count, err
		}
		count++
	}
}

func runPerformancePipelineReuse(stream []byte, checker *ReplayChecker, key SessionKey) (int, error) {
	decoder := NewDecoder(bytes.NewReader(stream))
	frame := &Frame{}
	count := 0
	for {
		if err := decoder.DecodeInto(frame); err != nil {
			if errors.Is(err, io.EOF) {
				return count, nil
			}
			return count, err
		}
		if err := checker.Check(key, uint64(frame.ControlPacketID)); err != nil {
			return count, err
		}
		count++
	}
}

func TestParseReplayBudget100K(t *testing.T) {
	if raceDetectorEnabled {
		t.Skip("80ms budget is measured in non-race builds; -race is for data-race verification")
	}
	stream := buildPerformanceStream(t)
	key := SessionKey{ConnectionID: "performance", SessionID: performanceSession}

	if count, err := runPerformancePipeline(stream, NewReplayChecker(), key); err != nil || count != performanceFrameCount {
		t.Fatalf("warmup pipeline count=%d err=%v", count, err)
	}

	var best time.Duration
	for trial := 0; trial < 5; trial++ {
		checker := NewReplayChecker()
		start := time.Now()
		count, err := runPerformancePipeline(stream, checker, key)
		elapsed := time.Since(start)
		if err != nil || count != performanceFrameCount {
			t.Fatalf("timed pipeline trial %d count=%d err=%v", trial, count, err)
		}
		if trial == 0 || elapsed < best {
			best = elapsed
		}
		t.Logf("trial %d: %s for %d complex frames", trial, elapsed, count)
	}

	t.Logf("best 100k parse + replay: %s (budget 80ms)", best)
	if best > 80*time.Millisecond {
		t.Fatalf("100k parse + replay took %s, exceeds 80ms budget", best)
	}
}

func BenchmarkParseReplay100KComplex(b *testing.B) {
	stream := buildPerformanceStream(b)
	key := SessionKey{ConnectionID: "performance", SessionID: performanceSession}
	b.ReportAllocs()
	b.ResetTimer()

	for iteration := 0; iteration < b.N; iteration++ {
		count, err := runPerformancePipeline(stream, NewReplayChecker(), key)
		if err != nil || count != performanceFrameCount {
			b.Fatalf("iteration %d count=%d err=%v", iteration, count, err)
		}
	}
}

func BenchmarkParseReplay100KReuse(b *testing.B) {
	stream := buildPerformanceStream(b)
	key := SessionKey{ConnectionID: "performance", SessionID: performanceSession}
	b.ReportAllocs()
	b.ResetTimer()

	for iteration := 0; iteration < b.N; iteration++ {
		count, err := runPerformancePipelineReuse(stream, NewReplayChecker(), key)
		if err != nil || count != performanceFrameCount {
			b.Fatalf("reuse iteration %d count=%d err=%v", iteration, count, err)
		}
	}
}
