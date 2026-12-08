// Package pgwire provides an incremental streaming decoder and encoder for
// the PostgreSQL frontend/backend wire protocol version 3.0, designed for
// transparent connection multiplexers that must parse traffic without ever
// stalling a state machine on malformed input.
//
// # Framing model
//
// PostgreSQL uses two on-wire shapes:
//
//   - Startup-phase messages are an untyped big-endian Int32 length
//     (including the length word itself) followed by the payload. The first
//     payload word distinguishes StartupMessage (protocol version),
//     SSLRequest, GSSENCRequest and CancelRequest. The only single-byte
//     messages are the 'S'/'N'/'G' negotiation replies.
//   - Normal messages are a one-byte type tag, an Int32 length (including
//     itself) and the payload.
//
// Select the shape with PhaseStartup or PhaseNormal. The parser validates
// every length and count boundary:
//
//   - declared length below 4 (labelled) or below 8 (startup), or above
//     MaxInt32, is a hard ErrBadLength requiring Reset;
//   - frames larger than the configured single-frame capacity raise
//     ErrFrameTooLarge, after which the declared bytes are drained
//     automatically and parsing resumes with the next frame;
//   - typed readers reject missing NUL terminators, reads past the payload
//     and Bind format-code/parameter count mismatches without panicking;
//   - a Copy sub-protocol that ends before CopyDone/CopyFail is reported as
//     ErrCopyAborted through InputEOF.
//
// # Two parser APIs
//
// Stream is the allocation-free hot-path parser: Scan moves a cursor over
// buffered bytes and Frame returns an aliased view, sustaining multiple
// GB/s on a single core. Decoder wraps Stream with a queued Next API that
// copies each payload so frames can be retained across later writes.
//
// # Example (Stream)
//
//	var s pgwire.Stream
//	s.Phase = pgwire.PhaseNormal
//	for {
//	    n, _ := conn.Read(buf)
//	    if err := s.Write(buf[:n]); err != nil { // hard ErrBadLength
//	        s.Reset()
//	        break
//	    }
//	    for s.Scan() {
//	        if err := s.Err(); err != nil { // recoverable oversize
//	            continue
//	        }
//	        switch f := s.Frame(); f.Tag {
//	        case pgwire.TagParse:
//	            msg, err := pgwire.ParseParse(f.Payload)
//	            _ = msg
//	            _ = err
//	        case pgwire.TagBind:
//	            msg, err := pgwire.ParseBind(f.Payload)
//	            _ = msg
//	            _ = err
//	        }
//	    }
//	}
package pgwire
