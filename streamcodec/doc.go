// Package streamcodec provides streaming encode/decode for the hardware
// out-of-band inspection controller. It handles two payload formats:
//
//   - DisplayID 2.0 variable-length data block structures (base section
//     plus extension sections), with per-section checksum verification,
//     data block payload bounds checking, and reserved revision-bit
//     validation.
//   - JEDEC DDR5 SPD 1024-byte binary configuration frames, with CRC-16
//     verification of both the base configuration block and the
//     module-specific block.
//
// Frames travel on the wire behind a 3-byte header (kind byte plus
// 16-bit little-endian payload length). Decoder accepts input in
// arbitrarily small pieces: decoding a stream byte-by-byte yields exactly
// the same frame sequence as decoding it in one shot. Malformed frames
// (checksum/CRC mismatch, payload length overrunning the available bytes,
// illegally set reserved bits) are reported as errors and never cause
// out-of-bounds access or panics.
//
// The parse and marshal functions are stateless and safe for concurrent
// use. Decoder is stateful and must be used from a single goroutine.
package streamcodec
