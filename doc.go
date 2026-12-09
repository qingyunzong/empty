// Package coaptcp implements a defensive RFC 8323 CoAP-over-TCP / TLS
// message codec suitable for untrusted, byte-oriented IoT gateway links.
//
// The package is split into three layers:
//
//   - Frame delimiting (FrameReader and SplitFrame) decodes the variable
//     Length nibble (13/14/15 extensions) and Token Length nibble directly
//     from the stream without any integer-overflow dependent indexing.
//   - Message parsing (ParseMessage) decodes Code, Token, Options (including
//     the 13/14 Delta/Length double extensions) and the 0xFF Payload Marker,
//     bounds-checking every read against the framed message length.
//   - Canonical serialization (Marshal / FrameWriter) round-trips parsed
//     messages back to the wire representation.
//
// All parsing entry points are pure functions over their input bytes (apart
// from the reader types, which hold an io.Reader) and therefore safe for
// concurrent use by multiple goroutines. Malformed or oversized frames are
// returned as sentinel-wrapped errors and never panic.
package coaptcp
