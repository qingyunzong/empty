// Error kinds and the ProtocolError wrapper live here; the package
// overview is in doc.go.

package rtr

import "errors"

// Sentinel errors describing the class of a protocol violation. Use
// errors.Is to match them against the returned *ProtocolError.
var (
	// ErrIncomplete means the supplied buffer does not yet contain a full
	// PDU. Feeding more bytes may succeed; it is never a fatal protocol
	// violation.
	ErrIncomplete = errors.New("rtr: incomplete PDU data")

	// ErrBadVersion means the protocol version octet is not zero.
	ErrBadVersion = errors.New("rtr: unsupported protocol version")

	// ErrUnknownType means the PDU type octet is not assigned by RFC 8210.
	ErrUnknownType = errors.New("rtr: unknown PDU type")

	// ErrUnsupportedType means the PDU type is assigned by RFC 8210 but is
	// not implemented by this package (for example the Router Key PDU).
	ErrUnsupportedType = errors.New("rtr: unsupported PDU type")

	// ErrBadLength means a fixed-size PDU carries a tampered length field or
	// an error report's nested lengths do not match its declared length.
	ErrBadLength = errors.New("rtr: PDU length field mismatch")

	// ErrBadFlags means reserved flag bits are set on a prefix PDU.
	ErrBadFlags = errors.New("rtr: reserved flag bits are set")

	// ErrBadPrefix means a prefix length / maximum length pair is out of
	// range or the maximum length is smaller than the prefix length.
	ErrBadPrefix = errors.New("rtr: prefix length out of range")

	// ErrReserved means an octet reserved as zero contains a non-zero value.
	ErrReserved = errors.New("rtr: reserved field is non-zero")

	// ErrOverflow means a nested length inside an Error Report PDU reaches
	// beyond the enclosing PDU bounds.
	ErrOverflow = errors.New("rtr: nested length exceeds PDU bounds")

	// ErrBadText means an Error Report text field is not valid UTF-8.
	ErrBadText = errors.New("rtr: error text is not valid UTF-8")

	// ErrPDUTooLarge means the declared PDU length exceeds the configured
	// per-instance memory bound.
	ErrPDUTooLarge = errors.New("rtr: PDU exceeds configured size limit")

	// ErrEncode means a PDU cannot be serialized because its fields violate
	// the wire format.
	ErrEncode = errors.New("rtr: cannot encode invalid PDU")
)

// ProtocolError annotates a protocol violation with the byte offset at
// which the offending PDU started. Offset is zero when the error originates
// from the slice-based DecodeFrame entry point.
type ProtocolError struct {
	// Offset is the stream position of the first octet of the bad PDU.
	Offset int64

	// Err is one of the exported sentinel errors.
	Err error

	// Detail carries optional human-readable context.
	Detail string
}

func (e *ProtocolError) Error() string {
	if e.Detail == "" {
		return e.Err.Error()
	}
	return e.Err.Error() + ": " + e.Detail
}

// Unwrap enables errors.Is / errors.As against the wrapped sentinel.
func (e *ProtocolError) Unwrap() error { return e.Err }

func proto(err error, detail string) error {
	return &ProtocolError{Err: err, Detail: detail}
}
