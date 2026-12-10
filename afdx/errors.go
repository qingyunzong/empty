package afdx

import (
	"errors"
	"strconv"
)

// ErrorKind identifies a stable, machine-checkable rejection class.
type ErrorKind string

const (
	KindBadPrefix          ErrorKind = "bad_prefix"
	KindUnsupportedVersion ErrorKind = "unsupported_version"
	KindUnsupportedFlags   ErrorKind = "unsupported_flags"
	KindInvalidChannel     ErrorKind = "invalid_channel"
	KindVLIDOutOfRange     ErrorKind = "vlid_out_of_range"
	KindLengthOutOfRange   ErrorKind = "length_out_of_range"
	KindTruncated          ErrorKind = "truncated_frame"
	KindIllegalSequence    ErrorKind = "illegal_sequence_wrap"
	KindInvalidConfig      ErrorKind = "invalid_config"
	KindMemoryLimit        ErrorKind = "memory_limit"
)

// Sentinel errors allow callers to classify failures with errors.Is.
var (
	ErrBadPrefix          = errors.New("afdx: invalid link prefix")
	ErrUnsupportedVersion = errors.New("afdx: unsupported protocol version")
	ErrUnsupportedFlags   = errors.New("afdx: unsupported header flags")
	ErrInvalidChannel     = errors.New("afdx: invalid redundancy channel")
	ErrVLIDOutOfRange     = errors.New("afdx: virtual link identifier out of range")
	ErrLengthOutOfRange   = errors.New("afdx: declared payload length out of range")
	ErrTruncated          = errors.New("afdx: truncated frame")
	ErrIllegalSequence    = errors.New("afdx: illegal AFDX sequence wrap state")
	ErrInvalidConfig      = errors.New("afdx: invalid decoder configuration")
	ErrMemoryLimit        = errors.New("afdx: configured memory limit exceeded")
	ErrNilFrame           = errors.New("afdx: nil frame")
)

// DecodeError records both the rejection class and the absolute stream offset
// of the offending record candidate.
type DecodeError struct {
	Kind           ErrorKind
	Offset         int64
	Cause          error
	VLID           uint16
	Sequence       uint8
	DeclaredLength int
	Available      int
}

func (e *DecodeError) Error() string {
	msg := "afdx: " + string(e.Kind) + " at offset " + strconv.FormatInt(e.Offset, 10)
	if e.Cause != nil {
		msg += ": " + e.Cause.Error()
	}
	return msg
}

// Unwrap exposes the corresponding sentinel error.
func (e *DecodeError) Unwrap() error {
	return e.Cause
}
