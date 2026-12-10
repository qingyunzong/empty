// Package c37118 implements streaming encoding and decoding of
// IEEE C37.118.2 synchrophasor frames for wide-area monitoring systems
// (WAMS): data frames, header frames, configuration frames 1 and 2, and
// command frames (including extended commands).
//
// A Decoder incrementally parses one PMU connection's byte stream. It
// resynchronizes on the 0xAA sync byte after corruption, validates the
// sync word, frame size, CRC-CCITT checksum and per-frame channel layout,
// and reports every discarded byte range as a *RejectError carrying an
// absolute stream offset. Decoding never panics on malformed input and
// its results (frames and rejection offsets) are independent of how the
// stream is chunked into Write calls.
//
// Memory per connection is strictly bounded: the working buffer never
// exceeds the configured limit (default 4 MiB) and declared channel
// counts are validated against the actual payload before any allocation.
//
// All frame types round-trip: decoding a frame and marshaling it again
// reproduces the original bytes. Configuration frame 3 (2011 amendment)
// is recognized but rejected as unsupported.
package c37118
