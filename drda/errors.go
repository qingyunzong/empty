package drda

import (
	"errors"
	"fmt"
)

// Code identifies a DRDA structural or chaining violation. The numeric values
// follow the DRDA SYNERRCD values used by interoperable servers.
type Code int

const (
	CodeDSSLengthTooShort                Code = 0x01
	CodeDSSLengthMismatch                Code = 0x02
	CodeBadMagic                         Code = 0x03
	CodeUnsupportedFormat                Code = 0x04
	CodeContinuationNotFound             Code = 0x05
	CodeChainingWithoutNextDSS           Code = 0x06
	CodeObjectLengthLessThanFour         Code = 0x07
	CodeObjectLengthMismatch             Code = 0x08
	CodeObjectLengthGreaterMaximum       Code = 0x09
	CodeObjectLengthLessThanMinimum      Code = 0x0A
	CodeObjectLengthNotAllowed           Code = 0x0B
	CodeWrongExtendedLength              Code = 0x0C
	CodeInvalidCorrelator                Code = 0x13
	CodeReservedValueNotAllowed          Code = 0x15
	CodeDSSContinuationTooSmall          Code = 0x16
	CodeChainSameCorrelationWithoutChain Code = 0x18
	CodeCorrelationMismatchAfterHint     Code = 0x19
	CodeChainContinueWithoutChain        Code = 0x1A
	CodeInvalidCodePoint                 Code = 0x1D
)

// ProtocolError describes a rejected DRDA byte stream. It never contains
// attacker-controlled slices that the caller must retain.
type ProtocolError struct {
	Code    Code
	Offset  int
	Message string
	Err     error
}

func (e *ProtocolError) Error() string {
	if e == nil {
		return "drda: <nil protocol error>"
	}
	msg := fmt.Sprintf("drda: %s (SYNERRCD %02X, offset %d)", e.Code.String(), int(e.Code), e.Offset)
	if e.Message != "" {
		msg += ": " + e.Message
	}
	if e.Err != nil {
		msg += ": " + e.Err.Error()
	}
	return msg
}

// Unwrap exposes a wrapped I/O or boundary error.
func (e *ProtocolError) Unwrap() error {
	if e == nil {
		return nil
	}
	return e.Err
}

// Error is the public alias for ProtocolError.
type Error = ProtocolError

// AsProtocolError returns the first *ProtocolError in err's chain.
func AsProtocolError(err error) (*ProtocolError, bool) {
	var target *ProtocolError
	if errors.As(err, &target) {
		return target, true
	}
	return nil, false
}

func (c Code) String() string {
	switch c {
	case CodeDSSLengthTooShort:
		return "DSS header length less than 6"
	case CodeDSSLengthMismatch:
		return "DSS header length does not match available bytes"
	case CodeBadMagic:
		return "DSS magic byte is not 0xD0"
	case CodeUnsupportedFormat:
		return "DSS format byte is not recognized or supported"
	case CodeContinuationNotFound:
		return "DSS continuation specified but no preceding chain was found"
	case CodeChainingWithoutNextDSS:
		return "DSS chaining specified but no following DSS was found"
	case CodeObjectLengthLessThanFour:
		return "DDM object length is less than four"
	case CodeObjectLengthMismatch:
		return "DDM object length does not match available bytes"
	case CodeObjectLengthGreaterMaximum:
		return "DDM object length is greater than the allowed maximum"
	case CodeObjectLengthLessThanMinimum:
		return "DDM object length is less than the required minimum"
	case CodeObjectLengthNotAllowed:
		return "DDM object length is not allowed"
	case CodeWrongExtendedLength:
		return "incorrect DDM extended length field"
	case CodeInvalidCorrelator:
		return "invalid request correlation identifier"
	case CodeReservedValueNotAllowed:
		return "reserved DSS format value is not allowed"
	case CodeDSSContinuationTooSmall:
		return "DSS continuation is less than or equal to two"
	case CodeChainSameCorrelationWithoutChain:
		return "Same Correlation flag is set while Chained is clear"
	case CodeCorrelationMismatchAfterHint:
		return "previous DSS requested the same correlation identifier but the identifiers differ"
	case CodeChainContinueWithoutChain:
		return "Continue flag is set while Chained is clear"
	case CodeInvalidCodePoint:
		return "invalid DDM code point"
	default:
		return "DRDA protocol violation"
	}
}

func protocolError(code Code, offset int, message string) *ProtocolError {
	return &ProtocolError{Code: code, Offset: offset, Message: message}
}

func wrapProtocolError(code Code, offset int, message string, err error) *ProtocolError {
	return &ProtocolError{Code: code, Offset: offset, Message: message, Err: err}
}

// ErrTruncated is returned when a complete DSS header or frame is not available.
var ErrTruncated = errors.New("drda: truncated DSS stream")
