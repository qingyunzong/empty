//go:build race

package eigrp

// raceEnabled is true under the race detector, which makes absolute
// timing measurements unrepresentative.
const raceEnabled = true
