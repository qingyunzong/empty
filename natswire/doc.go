// Package natswire is a streaming codec for the NATS hybrid line protocol
// covering both client-to-server and server-to-client operations.
//
// A Decoder accepts arbitrary chunk boundaries — whole frames, random
// splits or one byte at a time — and produces the same frame sequence and
// rejection point for every chunking of an identical byte stream. It is
// designed for high-throughput gateways:
//
//   - control lines, declared payloads and per-connection buffering are
//     each bounded by Config, with a default four-megabyte buffer ceiling;
//   - payload slices alias the decoder buffer and are copied only when the
//     caller invokes Message.Clone;
//   - every malformed input is reported as a *ProtocolError instead of
//     panicking, and parsing halts until Decoder.Reset.
//
// AppendMessage / Encode perform the reverse direction and validate with
// the same grammar the decoder enforces, so accepted frames round-trip
// byte-for-byte.
package natswire
