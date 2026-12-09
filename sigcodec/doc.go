// Package sigcodec provides a dependency-free, streaming Go codec for the
// MGCP (RFC 3435) and Megaco/H.248.1 text transactions referenced by RFC 5125.
//
// The package is designed for an audit agent sitting on fragmented TCP byte
// streams. Decoder.Next accepts arbitrary io.Reader implementations and is
// invariant to read chunk boundaries, including one byte at a time. Every
// accumulated frame is capped at DefaultMaxMessageSize (4 MiB). ParseFrame and
// EncodeFrame are stateless and safe for concurrent use; one Decoder should be
// used by a single goroutine for its underlying stream.
//
// Basic usage:
//
//	dec := sigcodec.NewDecoder(conn)
//	for {
//	    frame, err := dec.Next()
//	    if errors.Is(err, io.EOF) {
//	        break
//	    }
//	    if err != nil {
//	        // Log sigcodec.DecodeError with Line/Offset and continue or resync.
//	        return err
//	    }
//	    audit(frame)
//	}
package sigcodec
