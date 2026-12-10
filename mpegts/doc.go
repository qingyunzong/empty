// Package mpegts implements bounded, panic-free MPEG-TS (ISO/IEC 13818-1)
// packet decoding, continuity checking, and round-trip encoding.
//
// The package is intended to be embedded directly by a broadcast streaming
// gateway. Use Decoder for long-lived io.Reader streams or Parser when bytes
// arrive as arbitrary chunks. Decoder keeps a fixed reusable read buffer and
// never accumulates an entire stream.
package mpegts
