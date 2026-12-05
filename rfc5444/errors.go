package rfc5444

import (
	"errors"
	"fmt"
)

// Sentinel errors allow callers to classify malformed frames.
var (
	ErrInvalidVersion     = errors.New("rfc5444: unsupported packet version")
	ErrTruncated          = errors.New("rfc5444: truncated element")
	ErrInvalidFlags       = errors.New("rfc5444: invalid flag combination")
	ErrInvalidLength      = errors.New("rfc5444: invalid length")
	ErrInvalidAddress     = errors.New("rfc5444: invalid address")
	ErrInvalidPrefix      = errors.New("rfc5444: invalid prefix length")
	ErrInvalidTLV         = errors.New("rfc5444: invalid TLV")
	ErrIndexRange         = errors.New("rfc5444: TLV index is outside the address block")
	ErrOverlappingTLV     = errors.New("rfc5444: same-type TLV index intervals overlap")
	ErrInvalidMessageSize = errors.New("rfc5444: invalid message size")
	ErrTooLarge           = errors.New("rfc5444: encoded element exceeds a uint16 length field")
)

// ParseError records where a syntactic or semantic validation failure occurred.
type ParseError struct {
	Element string
	Offset  int
	Err     error
}

func (e *ParseError) Error() string {
	return fmt.Sprintf("rfc5444: %s at offset %d: %v", e.Element, e.Offset, e.Err)
}

func (e *ParseError) Unwrap() error { return e.Err }

func parseErrorf(element string, offset int, format string, args ...any) error {
	return &ParseError{
		Element: element,
		Offset:  offset,
		Err:     fmt.Errorf(format, args...),
	}
}

func wrapParseError(element string, offset int, err error) error {
	if err == nil {
		return nil
	}
	return &ParseError{Element: element, Offset: offset, Err: err}
}
