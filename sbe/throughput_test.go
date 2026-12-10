//go:build !race

package sbe_test

import (
	"os"
	"runtime"
	"testing"
	"time"

	"prescreen.local/ps-877bc5ccb7/sbe"
)

func TestDecodeThroughputRequirement(t *testing.T) {
	if os.Getenv("SBE_RUN_PERF") != "1" {
		t.Skip("set SBE_RUN_PERF=1 to run the strict 600000 frames/s acceptance check")
	}
	frame := mustEncodeMarket(t, sampleMarketSnapshot())
	var snapshot sbe.MarketSnapshot

	oldGOMAXPROCS := runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(oldGOMAXPROCS)

	const iterations = 200_000
	start := time.Now()
	for i := 0; i < iterations; i++ {
		if err := sbe.DecodeMarketInto(frame, &snapshot); err != nil {
			t.Fatal(err)
		}
	}
	elapsed := time.Since(start)
	rate := float64(iterations) / elapsed.Seconds()
	t.Logf("single-core decode rate: %.0f frames/s (%s for %d frames)", rate, elapsed, iterations)
	if rate < 600_000 {
		t.Fatalf("decode rate %.0f frames/s below required 600000", rate)
	}
}
