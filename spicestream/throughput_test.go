package spicestream_test

import (
	"testing"
	"time"

	"prescreen.local/ps-cc6a3daa3c/spicestream"
)

const requiredFramesPerSecond = 350_000

func TestThroughputAtLeast350kFramesPerSecond(t *testing.T) {
	if testing.Short() {
		t.Skip("throughput test skipped in -short mode")
	}
	if raceDetectorEnabled {
		t.Skip("throughput threshold is measured without the race detector")
	}

	frame := encodeMiniFrame(t, spicestream.MessageFirstChannelSpecific, make([]byte, 32))
	reader := spicestream.NewMiniReader(&cyclicReader{frame: frame},
		spicestream.WithChannel(spicestream.ChannelDisplay, spicestream.DirectionServerToClient))

	const totalFrames = 350_000
	start := time.Now()
	for i := 0; i < totalFrames; i++ {
		frame, err := reader.ReadFrame()
		if err != nil {
			t.Fatalf("frame %d: %v", i, err)
		}
		if len(frame.Body) != 32 {
			t.Fatalf("frame %d body length = %d", i, len(frame.Body))
		}
	}
	elapsed := time.Since(start)
	framesPerSecond := float64(totalFrames) / elapsed.Seconds()
	t.Logf("decoded %d mini frames in %s: %.0f frames/s", totalFrames, elapsed, framesPerSecond)
	if framesPerSecond < requiredFramesPerSecond {
		t.Fatalf("throughput %.0f frames/s is below %d", framesPerSecond, requiredFramesPerSecond)
	}
}
