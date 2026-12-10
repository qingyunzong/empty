//go:build !race

package eigrp

// raceEnabled is false in normal builds; see race_on.go for the
// instrumented counterpart.
const raceEnabled = false
