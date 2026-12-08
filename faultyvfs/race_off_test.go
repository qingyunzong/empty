//go:build !race

package faultyvfs

// raceEnabled is false for normal (non-instrumented) test runs.
const raceEnabled = false
