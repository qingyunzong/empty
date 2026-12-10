// Package quicwire implements RFC 9000 QUIC variable-length integers and
// streaming encode/decode/validation for every QUIC frame type.
//
// All parsers are bounds-checked and never panic on malformed input: truncated
// varints, over-long length fields, integer overflow and ACK range underflow
// are reported as errors instead.
package quicwire

import "errors"

// Sentinel errors returned by the package. Callers can use errors.Is to test
// for a specific failure class.
var (
	// ErrIncomplete means the buffered input does not yet contain a complete
	// frame or varint. StreamReader treats this as "read more bytes"; packet
	// parsers treat it as a malformed (truncated) packet.
	ErrIncomplete = errors.New("quicwire: incomplete varint or frame")

	// ErrNonCanonicalVarInt means a varint uses a longer encoding than its
	// value requires, which RFC 9000 forbids for generated/accepted frames.
	ErrNonCanonicalVarInt = errors.New("quicwire: non-canonical varint encoding")

	// ErrVarIntTooLarge means a value exceeds the 62-bit QUIC varint limit
	// (2^62-1) and cannot be encoded.
	ErrVarIntTooLarge = errors.New("quicwire: varint value exceeds 2^62-1")

	// ErrUnknownFrameType means a frame type byte is not defined by RFC 9000.
	ErrUnknownFrameType = errors.New("quicwire: unknown or reserved frame type")

	// ErrIntegerOverflow means an offset+length style sum would exceed
	// 2^62-1 (or overflow uint64).
	ErrIntegerOverflow = errors.New("quicwire: integer overflow")

	// ErrAckRangeUnderflow means an ACK range references packet numbers below
	// zero (First Ack Range > Largest Acknowledged, or a Gap/Ack Range block
	// underflows the preceding range).
	ErrAckRangeUnderflow = errors.New("quicwire: ack range underflow")

	// ErrInvalidLength means a length or count field is inconsistent with the
	// remaining packet bytes.
	ErrInvalidLength = errors.New("quicwire: invalid length or count field")

	// ErrInvalidConnectionID means a NEW_CONNECTION_ID frame carries a
	// connection ID whose length is outside 1..20.
	ErrInvalidConnectionID = errors.New("quicwire: invalid connection id length")

	// ErrInvalidFrame means frame fields are internally inconsistent.
	ErrInvalidFrame = errors.New("quicwire: invalid frame")

	// ErrFrameTooLarge means a frame exceeds the StreamReader size budget,
	// protecting against adversarial length fields forcing huge allocations.
	ErrFrameTooLarge = errors.New("quicwire: frame exceeds configured size budget")
)
