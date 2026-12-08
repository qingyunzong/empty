package ospfv3

import (
	"errors"
	"fmt"
)

// Sentinel errors returned by the decoder and validator. Callers can use
// errors.Is to classify malformed input without inspecting error strings.
var (
	ErrShortBuffer    = errors.New("ospfv3: short buffer")
	ErrVersion        = errors.New("ospfv3: unsupported version")
	ErrPacketType     = errors.New("ospfv3: unsupported packet type")
	ErrPacketLength   = errors.New("ospfv3: invalid packet length")
	ErrChecksum       = errors.New("ospfv3: checksum mismatch")
	ErrAge            = errors.New("ospfv3: LS age exceeds maximum")
	ErrLSALength      = errors.New("ospfv3: invalid LSA length")
	ErrLSAType        = errors.New("ospfv3: invalid LSA type")
	ErrBodyLength     = errors.New("ospfv3: invalid body length")
	ErrPrefixLength   = errors.New("ospfv3: invalid prefix length")
	ErrPrefixAlign    = errors.New("ospfv3: invalid prefix alignment")
	ErrReserved       = errors.New("ospfv3: non-zero reserved field")
	ErrTrailingData   = errors.New("ospfv3: trailing data")
	ErrMissingBody    = errors.New("ospfv3: missing packet body")
	ErrBodyMismatch   = errors.New("ospfv3: body does not match packet type")
	ErrBufferTooSmall = errors.New("ospfv3: destination buffer too small")
	ErrLSACount       = errors.New("ospfv3: LSA count mismatch")
	ErrPrefixCount    = errors.New("ospfv3: prefix count mismatch")
	ErrUnknownLSA     = errors.New("ospfv3: malformed unknown LSA")
)

// ParseError annotates a validation failure with the field and absolute
// offset at which it was detected. Offset is zero based.
type ParseError struct {
	Field  string
	Offset int
	Err    error
}

func (e *ParseError) Error() string {
	if e == nil {
		return "<nil>"
	}
	if e.Field == "" {
		return fmt.Sprintf("ospfv3: offset %d: %v", e.Offset, e.Err)
	}
	return fmt.Sprintf("ospfv3: %s at offset %d: %v", e.Field, e.Offset, e.Err)
}

func (e *ParseError) Unwrap() error { return e.Err }

func at(field string, offset int, err error) error {
	return &ParseError{Field: field, Offset: offset, Err: err}
}
