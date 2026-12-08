// Package mqtt5 is an incremental streaming codec for MQTT 5.0 control
// packets, built for high-concurrency broker ingestion.
//
// It decodes and encodes all fourteen control packet types
// (CONNECT, CONNACK, PUBLISH, PUBACK, PUBREC, PUBREL, PUBCOMP, SUBSCRIBE,
// SUBACK, UNSUBSCRIBE, UNSUBACK, PINGREQ, PINGRESP, DISCONNECT and AUTH)
// and every MQTT 5.0 property identifier.
//
// # Security hardened decoding
//
// The decoder is safe against adversarial input and never panics:
//
//   - Five-byte variable byte integers (a continuation bit on the 4th
//     remaining-length byte) are rejected with CodeFiveByteVBI.
//   - Non-minimal variable byte integer encodings are rejected with
//     CodeNonMinimalVBI, including non-minimal property lengths and
//     subscription identifiers.
//   - A Property Length that reaches past the remaining frame is rejected
//     with CodePropertyLength; property parsing is bounded by a sub-cursor
//     and can never touch neighboring fields.
//   - Repeated single-valued property identifiers are rejected with
//     CodeDuplicateProperty; User Property (and, in SUBSCRIBE,
//     Subscription Identifier) remain legally repeatable.
//   - Strings enforce the MQTT UTF-8 rules: well-formed UTF-8 without
//     overlong encodings or code points above U+10FFFF, without U+0000
//     (CodeNullInString) and without UTF-16 surrogates
//     (CodeSurrogateInString).
//   - QoS 3 and DUP=1 with QoS 0 on PUBLISH, zero packet identifiers where
//     non-zero is required, reserved fixed-header flags, reserved SUBSCRIBE
//     option bits and retain handling 3 all return precise error codes.
//
// Every error is an *Error carrying both an internal Code (via ErrorCode)
// and the wire-level MQTT Reason Code a broker should send back.
//
// # Incremental streaming
//
// Decode parses one complete packet from a contiguous buffer. StreamDecoder
// reassembles packets across arbitrary TCP segment boundaries; the result of
// feeding bytes in any chunk sizes is identical to one-shot Decode.
// PacketReader adapts an io.Reader such as a net.Conn.
//
// Decoded payload and binary-data fields alias the input buffer (zero copy).
// StreamDecoder detaches unconsumed bytes into a fresh buffer on Feed so
// packets already handed to the caller are never mutated.
package mqtt5
