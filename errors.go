package rdb

import (
	"errors"
	"fmt"
	"io"
)

// Sentinel errors. Decoder errors wrap exactly one of these values, so callers
// can use errors.Is to distinguish malformed input from an I/O failure.
var (
	ErrBadMagic           = errors.New("rdb: invalid REDIS magic")
	ErrInvalidHeader      = errors.New("rdb: invalid RDB header")
	ErrUnsupportedVersion = errors.New("rdb: unsupported RDB version")
	ErrMalformedLength    = errors.New("rdb: malformed length encoding")
	ErrLengthOutOfRange   = errors.New("rdb: length exceeds input or configured limit")
	ErrTruncated          = fmt.Errorf("rdb: truncated input: %w", io.ErrUnexpectedEOF)
	ErrUnexpectedOpcode   = errors.New("rdb: unexpected opcode")
	ErrDanglingMetadata   = errors.New("rdb: metadata opcode is not followed by a value")
	ErrUnsupportedType    = errors.New("rdb: unsupported value type")
	ErrMalformedEncoding  = errors.New("rdb: malformed encoded value")
	ErrChecksum           = errors.New("rdb: checksum mismatch")
	ErrTrailingData       = errors.New("rdb: trailing data after end of snapshot")
	ErrLimit              = errors.New("rdb: configured decoder limit exceeded")
	ErrInternal           = errors.New("rdb: internal decoder failure")
)

// Common aliases for callers that use slightly different terminology.
var (
	ErrInvalidVersion    = ErrUnsupportedVersion
	ErrMalformed         = ErrMalformedEncoding
	ErrTooLarge          = ErrLimit
	ErrUnexpectedEOF     = ErrTruncated
	ErrChecksumMismatch  = ErrChecksum
	ErrUnsupportedOpcode = ErrUnexpectedOpcode
)

// ParseError adds the byte offset and parsing step to an underlying sentinel
// error. Offset is the position of the first byte of the failing item.
type ParseError struct {
	Offset int64
	Op     string
	Err    error
}

func (e *ParseError) Error() string {
	if e == nil {
		return "<nil>"
	}
	if e.Op == "" {
		return fmt.Sprintf("rdb: offset %d: %v", e.Offset, e.Err)
	}
	return fmt.Sprintf("rdb: offset %d (%s): %v", e.Offset, e.Op, e.Err)
}

func (e *ParseError) Unwrap() error { return e.Err }

// DecodeError is an alias kept for callers that prefer that spelling.
type DecodeError = ParseError

func parseErr(offset int64, op string, err error) error {
	if err == nil {
		return nil
	}
	return &ParseError{Offset: offset, Op: op, Err: err}
}
