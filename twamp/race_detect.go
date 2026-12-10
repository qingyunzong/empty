//go:build race

package twamp

// raceDetectorEnabled is true when the test binary was built with -race.
// Throughput thresholds are asserted only in non-race runs; the race run
// validates concurrency correctness instead.
const raceDetectorEnabled = true
