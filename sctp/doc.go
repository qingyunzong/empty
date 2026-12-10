// Package sctp implements a panic-free, concurrency-safe RFC 4960 SCTP
// packet and chunk codec.
//
// The package covers three layers:
//
//   - Whole SCTP datagrams: DecodePacket, WalkPacket and MarshalPacket handle
//     the 12-byte common header, CRC-32C verification and every chunk
//     (including unknown chunk types, which are passed through verbatim).
//   - Nested chunk streams: IterateChunks walks padded chunk byte streams with
//     strict boundary checks, while ParseSACK, ParseDATA, ParseINIT and
//     IterateParameters provide typed access to the common chunk payloads.
//   - Framed byte streams: FrameDecoder and FrameEncoder embed SCTP packets in
//     a length-prefixed framing so that packets can be recovered from arbitrary
//     TCP-style fragmentation. Feeding the same bytes in any split yields the
//     same decoded packet sequence.
//
// All decode and parse entry points recover from internal panics and return
// sentinel errors instead, so malformed adversarial input cannot crash the
// caller. Stateless functions are safe for concurrent use; the stateful stream
// types protect their internals with a mutex.
package sctp
