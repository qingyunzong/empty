// Package rfb provides a streaming, memory-bounded validator and incremental
// codec for the RFB (VNC) server messages that carry frame-buffer updates:
// FramebufferUpdate with the Raw, CopyRect, RRE, Hextile and ZRLE encodings,
// and SetColourMapEntries.
//
// The decoder is a resumable state machine. Input may be delivered in chunks
// of any size, including one byte at a time: the sequence of validated events
// is identical regardless of the segmentation. Every width/height sum is
// performed in 32/64-bit arithmetic and checked against both the 16-bit wire
// range and the configured viewport before any payload is buffered, so
// malicious rectangles can never drive an oversized allocation or an integer
// wraparound. Retained input never exceeds Config.MaxBuffered and ZRLE
// inflation is hard-capped at Config.MaxDecompressed.
//
// The decoder never panics on malformed input: protocol violations are
// reported as typed errors and poison the decoder. A Decoder may be shared
// between goroutines; individual Feed calls are serialized internally.
package rfb
