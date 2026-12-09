package openvpnframe

import (
	"errors"
	"fmt"
)

// Sentinel errors describing the exact class of a rejected frame. Use
// errors.Is to test for a class; *ParseError wraps the matching sentinel and
// carries boundary context (offset / required / available bytes).
var (
	// ErrEmptyFrame is returned when the input buffer has zero length.
	ErrEmptyFrame = errors.New("openvpnframe: empty frame")

	// ErrShortFirstByte is returned when the opcode/key-id byte is missing.
	ErrShortFirstByte = errors.New("openvpnframe: frame is shorter than the opcode/key-id byte")

	// ErrUnknownOpcode is returned in strict mode for an opcode outside the
	// OpenVPN opcode table.
	ErrUnknownOpcode = errors.New("openvpnframe: unknown OpenVPN opcode")

	// ErrOpcodeClass is returned by the control-header parser when the first
	// byte identifies a data or unknown opcode whose layout differs.
	ErrOpcodeClass = errors.New("openvpnframe: opcode does not carry a control/ACK header")

	// ErrShortLocalSession is returned when the 8-byte local session ID is cut.
	ErrShortLocalSession = errors.New("openvpnframe: truncated 8-byte local session ID")

	// ErrShortSequence is returned when the 4-byte outer Packet-ID is cut.
	ErrShortSequence = errors.New("openvpnframe: truncated 4-byte Packet-ID sequence")

	// ErrShortAckCount is returned when the ACK count byte itself is missing.
	ErrShortAckCount = errors.New("openvpnframe: truncated ACK count byte")

	// ErrShortAckArray is the primary overrun guard: the declared ACK count
	// multiplied by four exceeds the bytes remaining in the buffer.
	ErrShortAckArray = errors.New("openvpnframe: ACK count exceeds the remaining buffer (ACK array overrun)")

	// ErrShortRemoteSession is returned when the 8-byte remote/peer session
	// ID immediately following the ACK array is absent. The dangerous case is
	// a non-zero ACK count with no remote session ID.
	ErrShortRemoteSession = errors.New("openvpnframe: missing 8-byte remote session ID after ACK array")

	// ErrShortPeerSession is returned for P_DATA_V2 when the 4-byte peer
	// session ID is truncated.
	ErrShortPeerSession = errors.New("openvpnframe: truncated 4-byte P_DATA_V2 peer session ID")

	// ErrTruncatedAuthTail is returned when a policy-configured HMAC
	// authentication tail is shorter than its expected fixed length.
	ErrTruncatedAuthTail = errors.New("openvpnframe: truncated HMAC authentication tail")

	// ErrInvalidAuthLength is returned for an impossible auth-tail length.
	ErrInvalidAuthLength = errors.New("openvpnframe: invalid authentication tail length")

	// ErrAckCountTooLarge is returned by the encoder when more than 255 ACKs
	// are supplied (the count field is one byte).
	ErrAckCountTooLarge = errors.New("openvpnframe: ACK count exceeds the one-byte field")

	// ErrAuthLengthMismatch is returned by the encoder when an explicit tail
	// length disagrees with the supplied tail bytes.
	ErrAuthLengthMismatch = errors.New("openvpnframe: auth tail length does not match supplied tail")

	// ErrReplay is returned by Validator when the outer Packet-ID is already
	// recorded in the replay window (or falls outside the window).
	ErrReplay = errors.New("openvpnframe: Packet-ID rejected by replay window")
)

// ParseError annotates a sentinel error with the boundary that failed.
type ParseError struct {
	// Field is the header field being parsed, e.g. "ack-array".
	Field string
	// Offset is the buffer offset where the field starts.
	Offset int
	// Need is the number of bytes the field requires (0 when not applicable).
	Need int
	// Have is the number of bytes available from Offset (0 when not applicable).
	Have int
	// Code is the wrapped sentinel error.
	Code error
}

func (e *ParseError) Error() string {
	if e.Need > 0 || e.Have > 0 {
		return fmt.Sprintf("openvpnframe: %s at offset %d requires %d bytes but %d remain: %v",
			e.Field, e.Offset, e.Need, e.Have, e.Code)
	}
	return fmt.Sprintf("openvpnframe: %s: %v", e.Field, e.Code)
}

// Unwrap exposes the sentinel so errors.Is/errors.As work.
func (e *ParseError) Unwrap() error { return e.Code }

func boundaryError(code error, field string, offset, need, have int) error {
	return &ParseError{Field: field, Offset: offset, Need: need, Have: have, Code: code}
}
