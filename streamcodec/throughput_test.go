package streamcodec

import (
	"runtime"
	"testing"
	"time"
)

// TestThroughputRequirement verifies the controller requirement of at
// least 400k frames per second on a single core.
func TestThroughputRequirement(t *testing.T) {
	if raceEnabled {
		t.Skip("throughput assertion is not meaningful under the race detector")
	}
	old := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(old)

	stream := benchStream(t)
	d := NewDecoder()
	const minWall = 300 * time.Millisecond
	start := time.Now()
	var total int64
	for time.Since(start) < minWall {
		d.Write(stream)
		for {
			_, err := d.Next()
			if err == ErrNeedMoreData {
				break
			}
			if err != nil {
				t.Fatalf("decode: %v", err)
			}
			total++
		}
	}
	elapsed := time.Since(start)
	rate := float64(total) / elapsed.Seconds()
	t.Logf("single-core throughput: %.0f frames/s (%d frames in %v)", rate, total, elapsed)
	if rate < 400_000 {
		t.Fatalf("throughput %.0f frames/s below required 400000 frames/s", rate)
	}
}
