package snmpv3

import (
	"errors"
	"fmt"
)

var (
	// ErrTruncated indicates that a TLV or its declared content extends past the buffer.
	ErrTruncated = errors.New("truncated BER data")
	// ErrInvalidTag indicates an unsupported or mismatched BER tag.
	ErrInvalidTag = errors.New("invalid BER tag")
	// ErrIndefiniteLength indicates an illegal indefinite length encoding.
	ErrIndefiniteLength = errors.New("indefinite BER length is not permitted")
	// ErrLengthOverflow indicates a long-form length wider than 64 bits.
	ErrLengthOverflow = errors.New("BER length exceeds 64 bits")
	// ErrNonCanonicalLength indicates a non-minimal length encoding.
	ErrNonCanonicalLength = errors.New("non-canonical BER length")
	// ErrLengthTooLarge indicates a declared length cannot fit the remaining buffer.
	ErrLengthTooLarge = errors.New("BER length exceeds available data")
	// ErrNonCanonicalInteger indicates a non-minimal two's-complement integer.
	ErrNonCanonicalInteger = errors.New("non-canonical integer encoding")
	// ErrIntegerOverflow indicates an integer cannot fit its destination type.
	ErrIntegerOverflow = errors.New("integer overflow")
	// ErrIntegerOutOfRange indicates an integer violates an SNMP field range.
	ErrIntegerOutOfRange = errors.New("integer outside allowed range")
	// ErrInvalidOID indicates a malformed or overflowing OBJECT IDENTIFIER.
	ErrInvalidOID = errors.New("invalid OBJECT IDENTIFIER")
	// ErrInvalidValue indicates a malformed SMIv2 VarBind value.
	ErrInvalidValue = errors.New("invalid SMIv2 value")
	// ErrTrailingData indicates bytes remain after a complete codec value.
	ErrTrailingData = errors.New("trailing BER data")
	// ErrUnsupportedVersion indicates a message version other than SNMPv3.
	ErrUnsupportedVersion = errors.New("unsupported SNMP version")
	// ErrUnsupportedSecurityModel indicates a security model other than USM.
	ErrUnsupportedSecurityModel = errors.New("unsupported SNMP security model")
	// ErrInvalidPDUType indicates an unknown or non-constructed PDU tag.
	ErrInvalidPDUType = errors.New("invalid SNMP PDU type")
	// ErrInvalidVarBind indicates a malformed VarBind.
	ErrInvalidVarBind = errors.New("invalid VarBind")
	// ErrInvalidMessage indicates a structurally incomplete message.
	ErrInvalidMessage = errors.New("invalid SNMPv3 message")
	// ErrNilMessage indicates a nil message was passed to an encoder.
	ErrNilMessage = errors.New("nil SNMPv3 message")
)

// ParseError wraps a protocol location with the underlying decoding error.
type ParseError struct {
	Context string
	Err     error
}

func (e *ParseError) Error() string {
	if e.Context == "" {
		return "snmpv3: " + e.Err.Error()
	}
	return "snmpv3: " + e.Context + ": " + e.Err.Error()
}

func (e *ParseError) Unwrap() error { return e.Err }

func wrapParse(context string, err error) error {
	if err == nil {
		return nil
	}
	return &ParseError{Context: context, Err: err}
}

func tagMismatch(want, got byte) error {
	return fmt.Errorf("%w: expected tag %#02x, got %#02x", ErrInvalidTag, want, got)
}

func fmtErrorf(format string, args ...any) error {
	return fmt.Errorf("snmpv3: "+format, args...)
}
