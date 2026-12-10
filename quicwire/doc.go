// Package quicwire implements the wire primitives of RFC 9000 QUIC:
// 62-bit variable-length integers (Section 16) and every frame type of
// Section 19, with streaming encode/decode and exhaustive validation.
//
// # Variable-length integers
//
// AppendVarInt/MarshalFrame always emit the shortest legal encoding and
// reject values above 2^62-1. ReadVarIntCanonical (used by every frame
// parser) additionally rejects non-minimal encodings; truncated inputs
// return ErrIncomplete rather than panicking.
//
// # Frames
//
// ParseFrame decodes one frame from a packet buffer with zero copies for
// data-bearing frames. StreamReader decodes frames whose bytes arrive split
// across Read calls, and StreamWriter performs the inverse. All 20 RFC 9000
// frame kinds are supported:
//
//	PADDING, PING, RESET_STREAM, STOP_SENDING, ACK/ACK_ECN, CRYPTO,
//	NEW_TOKEN, STREAM, MAX_DATA, MAX_STREAM_DATA, MAX_STREAMS,
//	DATA_BLOCKED, STREAM_DATA_BLOCKED, STREAMS_BLOCKED,
//	NEW_CONNECTION_ID, RETIRE_CONNECTION_ID, PATH_CHALLENGE,
//	PATH_RESPONSE, CONNECTION_CLOSE/APPLICATION_CLOSE, HANDSHAKE_DONE.
//
// # Safety guarantees
//
// Malformed input is always reported through typed errors, never panics:
//
//   - STREAM/CRYPTO offset+length sums above 2^62-1 -> ErrIntegerOverflow
//   - ACK First Ack Range above Largest Acknowledged, or GAP/block
//     underflows -> ErrAckRangeUnderflow
//   - reserved/unknown frame type bytes (e.g. 0x1f) -> ErrUnknownFrameType
//   - truncated frames in a stream -> io.ErrUnexpectedEOF
//   - frames exceeding the StreamReader size budget -> ErrFrameTooLarge
//
// Typical packet processing stays well above one million frames per core;
// see the benchmarks in the package tests.
package quicwire
