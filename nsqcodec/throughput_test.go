//go:build !race

package nsqcodec

import (
	"bytes"
	"errors"
	"io"
	"testing"
	"time"
)

// TestThroughputFloor verifies the single-core decode budget of 450 MB/s
// on a representative PUB stream. The race-instrumented build is excluded
// because the detector itself changes throughput; run Benchmark* for the
// uninstrumented numbers and `go test -race` for correctness.
func TestThroughputFloor(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput floor test")
	}

	const msgSize = 2 << 10
	const msgCount = 16 << 10 // 32 MiB payload
	data := buildPUBBenchData(msgSize, msgCount)

	decodeOnce := func() (int, time.Duration) {
		start := time.Now()
		d := NewDecoder(bytes.NewReader(data), Config{Mode: ModeClient})
		records := 0
		for {
			rec, err := d.Next()
			if errors.Is(err, io.EOF) {
				break
			}
			if err != nil {
				t.Fatalf("decode: %v", err)
			}
			if rec == nil {
				t.Fatal("nil record")
			}
			records++
		}
		return records, time.Since(start)
	}

	// Warm up caches and the Go runtime.
	if _, warm := decodeOnce(); warm <= 0 {
		t.Fatal("warm-up did not run")
	}

	const runs = 3
	var bestMBps float64
	var total time.Duration
	var records int
	for i := 0; i < runs; i++ {
		var dur time.Duration
		records, dur = decodeOnce()
		total += dur
		mbps := float64(len(data)) / dur.Seconds() / 1e6
		if mbps > bestMBps {
			bestMBps = mbps
		}
		t.Logf("run %d: %d records, %s, %.1f MB/s", i+1, records, dur, mbps)
	}
	avgMBps := float64(len(data)*runs) / total.Seconds() / 1e6
	t.Logf("average %.1f MB/s, best %.1f MB/s over %d runs (%d bytes/run)",
		avgMBps, bestMBps, runs, len(data))

	if bestMBps < 450 {
		t.Fatalf("single-core throughput %.1f MB/s (best) is below the 450 MB/s requirement", bestMBps)
	}
}
