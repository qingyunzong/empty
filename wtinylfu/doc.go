// Package wtinylfu provides a generic, concurrent W-TinyLFU cache built only
// on the Go standard library.
//
// The cache is composed of:
//
//   - a Window LRU that absorbs every freshly written key and short bursts of
//     one-shot traffic,
//   - a Segmented LRU Main area split into a Probation trial segment and a
//     Protected segment for keys that earned a second hit,
//   - a frequency admisor combining a 4-row Count-Min Sketch of 4-bit
//     saturating counters with a Doorkeeper Bloom filter, with periodic
//     halving-based aging once sampling period W elapses,
//   - a Hill Climber controller that nudges the Window/Main split using
//     adjacent-period window hit rates and immediately migrates nodes.
//
// Window evictees duel strictly (candidate frequency must be strictly greater)
// with the Probation LRU victim. Protected overflow demotes nodes back to the
// Probation head instead of discarding them.
package wtinylfu
