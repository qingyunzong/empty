// Package twamp implements a strict, streaming codec for the TWAMP-Control
// protocol defined by RFC 5357 (and the message layouts inherited from
// RFC 4656 OWAMP-Control).
//
// The package is intentionally dependency-free (Go standard library only) and
// is safe to import from measurement platform components that terminate many
// concurrent TWAMP-Control TCP connections.
//
// # Wire model
//
// TWAMP-Control runs over TCP (well-known port 862) and, unlike many other
// protocols, carries no length prefix.  Every message has a fixed size that
// is determined by the connection phase and, for session commands, by the
// one-octet Command Number.  A Decoder therefore reassembles a byte
// stream into exact fixed-size frames and rejects any frame that violates the
// RFC 5357 bitmap, reserved-field, length or accept-code rules.  Because
// framing depends only on the accumulated bytes, feeding the same byte stream
// as one chunk, as random chunks or one byte at a time yields exactly the same
// message sequence and the same error boundaries.
package twamp

import (
	"errors"
	"fmt"
)

// Error kinds returned by the codec.  Callers can use errors.Is to classify a
// *ProtocolError without inspecting its text.
var (
	// ErrTruncated means a frame ended before all of its fixed fields arrived.
	ErrTruncated = errors.New("twamp: truncated control frame")
	// ErrLength means a supplied frame has a size that does not match the
	// fixed wire layout of its message type.
	ErrLength = errors.New("twamp: control frame length mismatch")
	// ErrReserved means a MUST-be-zero / MBZ / padding region was non-zero.
	ErrReserved = errors.New("twamp: non-zero reserved (MBZ) field")
	// ErrMode means a Mode bitmap used an unknown bit or an illegal combination.
	ErrMode = errors.New("twamp: invalid TWAMP mode bitmap")
	// ErrAccept means an Accept code is outside the RFC 4656 section 3.3 set.
	ErrAccept = errors.New("twamp: invalid TWAMP accept code")
	// ErrCommand means a session command carried an unknown/forbidden number.
	ErrCommand = errors.New("twamp: unknown TWAMP command number")
	// ErrBufferLimit means the decoder reassembly cache exceeded its cap.
	ErrBufferLimit = errors.New("twamp: decoder buffer limit exceeded")
	// ErrPhase means a frame kind is not valid for the decoder profile/phase.
	ErrPhase = errors.New("twamp: message not expected in current phase")
	// ErrNegotiation means a selected mode was not advertised by the greeting.
	ErrNegotiation = errors.New("twamp: mode not negotiated by server greeting")
)

// ProtocolError describes a stable, non-panic protocol rejection.  Offset is
// the absolute byte offset of the start of the offending frame inside the
// decoded stream (zero when the error comes from a standalone Parse call).
type ProtocolError struct {
	// Kind is one of the Err* sentinel values.
	Kind error
	// Offset is the stream offset of the rejected frame, when known.
	Offset int64
	// Type is the message kind being decoded when the error occurred.
	Type Kind
	// Field names the offending wire field, e.g. "client-response.mode".
	Field string
	// Detail carries an optional human-readable explanation.
	Detail string
}

// Error implements error.
func (e *ProtocolError) Error() string {
	var msg string
	if e.Kind != nil {
		msg = e.Kind.Error()
	} else {
		msg = "twamp: protocol error"
	}
	if e.Type != KindUnknown {
		msg += " [" + e.Type.String() + "]"
	}
	if e.Field != "" {
		msg += " field=" + e.Field
	}
	if e.Offset > 0 {
		msg += fmt.Sprintf(" offset=%d", e.Offset)
	}
	if e.Detail != "" {
		msg += ": " + e.Detail
	}
	return msg
}

// Unwrap exposes the underlying sentinel so errors.Is/As work.
func (e *ProtocolError) Unwrap() error { return e.Kind }

// frameError builds a ProtocolError for a parser.
func frameError(kind error, field, detail string) *ProtocolError {
	return &ProtocolError{Kind: kind, Field: field, Detail: detail}
}

// asProtocolError returns the *ProtocolError contained in err, if any.
func asProtocolError(err error) *ProtocolError {
	var pe *ProtocolError
	if errors.As(err, &pe) {
		return pe
	}
	return nil
}
