// Package rsocket implements a bounded, allocation-conscious RSocket 1.0
// TCP stream codec for mesh proxy data paths.
//
// The package provides three layers:
//
//   - Frame and Frame.EncodeTCP/DecodeFrame implement the six-byte RSocket
//     header, the three-byte TCP length prefix, and all core frame layouts.
//   - Decoder.Feed consumes arbitrary byte chunks from one connection and
//     returns complete raw frames with deterministic absolute error offsets.
//   - Reassembler and FragmentFrame implement bounded FOLLOW fragmentation and
//     reassembly. Session combines the decoder and reassembler for a connection.
//
// A proxy read loop can use Session directly:
//
//	session := rsocket.NewSession(rsocket.DefaultConfig())
//	for {
//		n, err := conn.Read(buf)
//		raw, messages, err := session.Feed(buf[:n])
//		_ = raw
//		for _, message := range messages {
//			// Forward or dispatch the reassembled RSocket frame.
//		}
//		if err != nil {
//			// Close the connection and report the stable protocol offset.
//		}
//	}
//
// Decoder and Reassembler instances are intended to be owned by one connection,
// although their methods serialize access. Multiple connections should use
// separate instances and can be decoded concurrently.
package rsocket
