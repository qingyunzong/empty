//go:build race

package hzcodec

// raceEnabled reports whether the test binary was built with -race. The race
// detector roughly triples per-frame cost, so absolute throughput gates are
// skipped while correctness and concurrency checks still run.
const raceEnabled = true
