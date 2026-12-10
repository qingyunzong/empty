// Package rtr implements streaming encoding and decoding of the
// RPKI-to-Router protocol version 0 (RFC 8210) binary PDUs.
//
// # Capabilities
//
// The package handles the core PDU set: Serial Query (1), Reset Query (2),
// Cache Response (3), IPv4 Prefix (4), IPv6 Prefix (6), End of Data (7),
// Cache Reset (8), and Error Report (10). The Router Key PDU (9) is
// recognized but reported as unsupported, and unknown type numbers are
// rejected.
//
// Every malformed input — illegal protocol version, unknown type,
// tampered fixed PDU length, prefix/maximum-length pairs outside the
// address width or inverted, reserved-flag violations, and Error Report
// nested lengths that escape the enclosing PDU — is returned as a
// *ProtocolError wrapping one of the exported sentinel errors. Decoding
// never panics on hostile or truncated input.
//
// # Streaming and fragmentation
//
// Decoder wraps any io.Reader and makes no assumptions about read
// boundaries. The same byte stream yields the identical PDU sequence and
// the identical rejection offset whether delivered in one buffer, in
// random shards, or one octet at a time. Give each concurrent session its
// own Decoder; the type holds no shared mutable state.
//
// # Memory bounds
//
// A Decoder retains at most the configured per-PDU bound (WithMaxPDU,
// default DefaultMaxPDU = 4 MiB). Length fields advertising a larger PDU
// are rejected before any allocation beyond the bound occurs.
//
// # Typical use
//
//	dec, err := rtr.NewDecoder(conn) // or rtr.NewDecoder(conn, rtr.WithMaxPDU(1<<20))
//	if err != nil { ... }
//	for {
//		pdu, err := dec.Next()
//		if err == io.EOF { break }
//		if err != nil { // *rtr.ProtocolError with Offset
//			break
//		}
//		switch p := pdu.(type) {
//		case *rtr.IPv4Prefix:
//			// apply p.Flags / p.PrefixLen / p.MaxLen / p.Prefix / p.AutonomousSystem
//		case *rtr.EndOfData:
//			// session synchronized
//		}
//	}
package rtr
