// Package lisp implements a memory-safe, streaming codec for the LISP
// control-plane messages defined in RFC 9301.
//
// Supported message types are Map-Request (1), Map-Reply (2), Map-Register
// (3), Map-Notify (4) and Encapsulated Control Message (8), including nested
// encapsulation over IPv4/IPv6 and UDP. Every on-the-wire count, length,
// address family and prefix mask is validated against the bytes actually
// available before any allocation: inflated record or locator counts,
// out-of-range AFIs, over-wide masks and excessive encapsulation depth are
// reported as FrameError values and never cause panics.
//
// # One-shot decoding
//
// Use Marshal and DecodeFrame for self-contained datagrams:
//
//	wire, err := lisp.Marshal(reply)
//	msg, err := lisp.DecodeFrame(wire)
//
// # Stream decoding
//
// A Decoder reassembles frames from an arbitrary byte stream. The same byte
// sequence produces the same decoded messages and the same rejection offset
// whether it is fed whole, in random chunks or one byte at a time.
//
//	d := lisp.NewDecoder(&lisp.Config{MaxFrameBytes: 4 << 20})
//	d.Write(incoming)
//	for {
//		msg, err := d.Next()
//		if err != nil { /* fatal, inspect err.(*lisp.FrameError) */ }
//		if msg == nil { break } // need more stream bytes
//	}
//
// MaxFrameBytes bounds the bytes held for a single incomplete frame (default
// DefaultMaxFrameBytes), and MaxEncapsulationDepth bounds nested type-8
// headers. DecodeStream wraps an io.Reader for convenience.
package lisp
