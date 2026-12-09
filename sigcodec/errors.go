package sigcodec

import (
	"errors"
	"fmt"
)

const (
	// DefaultMaxMessageSize is the hard upper bound for one accumulated frame.
	DefaultMaxMessageSize = 4 * 1024 * 1024

	// ReadChunkSize is the fixed transport read granularity. It is kept separate
	// from the message limit so a read can contain a boundary plus a sticky tail.
	ReadChunkSize = 32 * 1024
)

var (
	// ErrMessageTooLarge means a single incomplete frame crossed the 4 MiB limit.
	ErrMessageTooLarge = errors.New("sigcodec: single message exceeds 4 MiB limit")

	// ErrTruncated means the byte stream ended before a line or brace group closed.
	ErrTruncated = errors.New("sigcodec: truncated protocol message")

	// ErrInvalidTransactionID means a transaction number is not a valid uint32.
	ErrInvalidTransactionID = errors.New("sigcodec: transaction identifier is outside uint32 range")

	// ErrMissingColon means an MGCP header parameter line has no colon delimiter.
	ErrMissingColon = errors.New("sigcodec: MGCP parameter line is missing colon delimiter")

	// ErrUnbalancedBraces means Megaco/H.248 brace nesting does not pair.
	ErrUnbalancedBraces = errors.New("sigcodec: unbalanced Megaco/H.248 braces")

	// ErrUnknownProtocol means the first line does not identify MGCP or Megaco.
	ErrUnknownProtocol = errors.New("sigcodec: unknown signaling protocol")

	// ErrInvalidMessage means a required field or wire syntax is invalid.
	ErrInvalidMessage = errors.New("sigcodec: invalid signaling message")
)

// DecodeError carries the stable sentinel wrapped by an error. Callers can use
// errors.Is to classify the failure and inspect Line/Offset for audit logs.
type DecodeError struct {
	Err      error
	Protocol Protocol
	Line     int
	Offset   int
	Detail   string
}

func (e *DecodeError) Error() string {
	if e == nil || e.Err == nil {
		return "sigcodec: decode error"
	}
	if e.Detail == "" {
		return e.Err.Error()
	}
	return fmt.Sprintf("%s: %s", e.Err.Error(), e.Detail)
}

func (e *DecodeError) Unwrap() error {
	if e == nil {
		return nil
	}
	return e.Err
}

func decodeError(err error, protocol Protocol, line, offset int, detail string) error {
	return &DecodeError{
		Err:      err,
		Protocol: protocol,
		Line:     line,
		Offset:   offset,
		Detail:   detail,
	}
}
