package twamp

import (
	"bytes"
	"io"
	"os"
	"runtime"
	"strconv"
	"testing"
	"time"
)

// prefixCycleReader yields a one-shot prefix (the Client Response handshake
// frame) and then repeats a session script forever.  It lets benchmarks and
// the throughput test drive an unbounded mixed stream through one Decoder.
type prefixCycleReader struct {
	prefix    []byte
	prefixPos int
	script    []byte
	scriptPos int
}

func (r *prefixCycleReader) Read(p []byte) (int, error) {
	if r.prefixPos < len(r.prefix) {
		n := copy(p, r.prefix[r.prefixPos:])
		r.prefixPos += n
		return n, nil
	}
	if len(r.script) == 0 {
		return 0, io.EOF
	}
	if r.scriptPos >= len(r.script) {
		r.scriptPos = 0
	}
	n := copy(p, r.script[r.scriptPos:])
	r.scriptPos += n
	if r.scriptPos >= len(r.script) {
		r.scriptPos = 0
	}
	return n, nil
}

// perfSessionScript builds a deterministic mixed legal/malformed client
// session loop: valid Start/Stop/Request plus three malformed-but-fixed-size
// frames that the decoder must reject at stable boundaries.
func perfSessionScript(tb testing.TB) []byte {
	tb.Helper()
	hmac := bytes.Repeat([]byte{0x5A}, 16)
	start, err := NewStartSessions(16, hmac)
	if err != nil {
		tb.Fatal(err)
	}
	stop, err := NewStopSessions(16, hmac)
	if err != nil {
		tb.Fatal(err)
	}
	req, err := NewRequestSession(IPVersion4, 41000, 862,
		[]byte{10, 1, 2, 3}, []byte{10, 4, 5, 6},
		Timestamp{Seconds: 1700000000}, Timestamp{Seconds: 30})
	if err != nil {
		tb.Fatal(err)
	}
	startBytes, err := start.MarshalBinary()
	if err != nil {
		tb.Fatal(err)
	}
	stopBytes, err := stop.MarshalBinary()
	if err != nil {
		tb.Fatal(err)
	}
	reqBytes, err := req.MarshalBinary()
	if err != nil {
		tb.Fatal(err)
	}

	badStart := append([]byte{}, startBytes...)
	badStart[2] = 0xFF // Reserved region non-zero
	badStop := append([]byte{}, stopBytes...)
	badStop[9] = 0x01 // MBZ region non-zero
	badRequest := append([]byte{}, reqBytes...)
	badRequest[3] = 0x01 // Conf-Sender bit set (illegal in TWAMP)

	var script []byte
	script = append(script, startBytes...)
	script = append(script, stopBytes...)
	script = append(script, reqBytes...)
	script = append(script, badStart...)
	script = append(script, badStop...)
	script = append(script, badRequest...)
	return script
}

func perfClientPrefix(tb testing.TB) []byte {
	tb.Helper()
	c, err := NewClientResponse(ModeUnauthenticated, nil, nil, nil)
	if err != nil {
		tb.Fatal(err)
	}
	b, err := c.MarshalBinary()
	if err != nil {
		tb.Fatal(err)
	}
	return b
}

// TestThroughput250kFPS is the single-core throughput acceptance check: a
// decoder processing a mixed legal/malformed fixed-frame stream must sustain
// at least 250,000 frame boundaries per second on one P.  The threshold can
// be overridden with TWAMP_MIN_FPS for constrained CI machines; the test is
// skipped under -race because the race detector changes the cost model and
// concurrency correctness is covered by TestConcurrent*Race.
func TestThroughput250kFPS(t *testing.T) {
	if raceDetectorEnabled {
		t.Skip("throughput threshold not asserted under the race detector")
	}
	minFPS := 250000.0
	if v := os.Getenv("TWAMP_MIN_FPS"); v != "" {
		parsed, err := strconv.ParseFloat(v, 64)
		if err != nil || parsed <= 0 {
			t.Fatalf("invalid TWAMP_MIN_FPS %q", v)
		}
		minFPS = parsed
	}
	frames := 250000
	if v := os.Getenv("TWAMP_PERF_FRAMES"); v != "" {
		if n, err := strconv.Atoi(v); err == nil && n > 0 {
			frames = n
		}
	}

	old := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(old)

	reader := &prefixCycleReader{prefix: perfClientPrefix(t), script: perfSessionScript(t)}
	dec := NewDecoder(reader, WithProfile(ProfileClient))

	// Warm up (also exercises the malformed branches and steady-state buffer).
	for i := 0; i < 20000; i++ {
		_, _ = dec.Decode()
	}

	start := time.Now()
	accepted, rejected := 0, 0
	for i := 0; i < frames; i++ {
		_, err := dec.Decode()
		if err != nil {
			if dec.Sticky() != nil {
				t.Fatalf("unexpected terminal decoder error at frame %d: %v", i, err)
			}
			rejected++
		} else {
			accepted++
		}
	}
	elapsed := time.Since(start)
	fps := float64(frames) / elapsed.Seconds()
	t.Logf("single-core mixed throughput: %d frames (accepted=%d rejected=%d) in %s = %.0f frames/s (threshold %.0f)",
		frames, accepted, rejected, elapsed, fps, minFPS)
	if fps < minFPS {
		t.Fatalf("throughput %.0f frames/s below required %.0f", fps, minFPS)
	}
}

// BenchmarkDecoderMixed measures the streaming decoder on the same mixed
// workload as TestThroughput250kFPS.
func BenchmarkDecoderMixed(b *testing.B) {
	reader := &prefixCycleReader{prefix: perfClientPrefix(b), script: perfSessionScript(b)}
	dec := NewDecoder(reader, WithProfile(ProfileClient))

	var sink Message
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		sink, _ = dec.Decode()
	}
	b.StopTimer()
	b.ReportMetric(float64(b.N)/b.Elapsed().Seconds(), "frames/s")
	runtime.KeepAlive(sink)
}

// BenchmarkParseRequestSession isolates fixed-frame parsing cost.
func BenchmarkParseRequestSession(b *testing.B) {
	r, err := NewRequestSession(IPVersion4, 41000, 862,
		[]byte{10, 1, 2, 3}, []byte{10, 4, 5, 6},
		Timestamp{Seconds: 1700000000}, Timestamp{Seconds: 30})
	if err != nil {
		b.Fatal(err)
	}
	frame, err := r.MarshalBinary()
	if err != nil {
		b.Fatal(err)
	}
	b.SetBytes(int64(len(frame)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_, _ = ParseRequestSession(frame)
	}
}
