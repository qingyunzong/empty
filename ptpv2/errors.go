package ptpv2

import (
	"errors"
	"fmt"
	"strings"
)

// ErrorKind identifies the stable rejection point of a PTPv2 stream.
type ErrorKind string

const (
	KindTruncated                ErrorKind = "truncated"
	KindHeaderTooShort           ErrorKind = "header-too-short"
	KindInvalidVersion           ErrorKind = "invalid-version"
	KindInvalidDomain            ErrorKind = "invalid-domain"
	KindInvalidTransportSpecific ErrorKind = "invalid-transport-specific"
	KindLengthConflict           ErrorKind = "length-conflict"
	KindBodyTooShort             ErrorKind = "body-too-short"
	KindUnsupportedMessageType   ErrorKind = "unsupported-message-type"
	KindTLVTruncated             ErrorKind = "tlv-truncated"
	KindTLVOutOfBounds           ErrorKind = "tlv-out-of-bounds"
	KindTLVOddLength             ErrorKind = "tlv-odd-length"
	KindMemoryLimit              ErrorKind = "memory-limit"
	KindInvalidOption            ErrorKind = "invalid-option"
	KindEncode                   ErrorKind = "encode-error"
)

// Sentinel errors allow callers to classify failures with errors.Is.
var (
	ErrTruncated        = errors.New("ptpv2: truncated PTP message")
	ErrHeaderTooShort   = errors.New("ptpv2: common header is shorter than 34 octets")
	ErrInvalidVersion   = errors.New("ptpv2: unsupported PTP version")
	ErrInvalidDomain    = errors.New("ptpv2: domain is not allowed by policy")
	ErrInvalidTransport = errors.New("ptpv2: transportSpecific is not allowed by policy")
	ErrLengthConflict   = errors.New("ptpv2: declared length conflicts with message type minimum")
	ErrBodyTooShort     = errors.New("ptpv2: message body is shorter than its fixed size")
	ErrUnsupportedType  = errors.New("ptpv2: unsupported message type")
	ErrTLV              = errors.New("ptpv2: malformed TLV chain")
	ErrMemoryLimit      = errors.New("ptpv2: decoder memory limit exceeded")
	ErrInvalidOption    = errors.New("ptpv2: invalid decoder option")
	ErrEncode           = errors.New("ptpv2: cannot encode message")
)

// ParseError is returned for every wire-format or policy rejection.
// Offset is the absolute byte offset of the rejected frame or TLV in the
// complete logical stream.
type ParseError struct {
	Kind   ErrorKind
	Offset int64
	Detail string
	Err    error
}

func (e *ParseError) Error() string {
	var builder strings.Builder
	fmt.Fprintf(&builder, "ptpv2: %s at offset %d", e.Kind, e.Offset)
	if e.Detail != "" {
		builder.WriteString(": ")
		builder.WriteString(e.Detail)
	}
	if e.Err != nil && !errors.Is(e.Err, ErrTLV) {
		builder.WriteString(" (")
		builder.WriteString(e.Err.Error())
		builder.WriteByte(')')
	}
	return builder.String()
}

// Unwrap exposes the corresponding sentinel error.
func (e *ParseError) Unwrap() error {
	if e.Err != nil {
		return e.Err
	}
	switch e.Kind {
	case KindTruncated:
		return ErrTruncated
	case KindHeaderTooShort:
		return ErrHeaderTooShort
	case KindInvalidVersion:
		return ErrInvalidVersion
	case KindInvalidDomain:
		return ErrInvalidDomain
	case KindInvalidTransportSpecific:
		return ErrInvalidTransport
	case KindLengthConflict:
		return ErrLengthConflict
	case KindBodyTooShort:
		return ErrBodyTooShort
	case KindUnsupportedMessageType:
		return ErrUnsupportedType
	case KindTLVTruncated, KindTLVOutOfBounds, KindTLVOddLength:
		return ErrTLV
	case KindMemoryLimit:
		return ErrMemoryLimit
	case KindInvalidOption:
		return ErrInvalidOption
	case KindEncode:
		return ErrEncode
	default:
		return errors.New("ptpv2: parse error")
	}
}

// AsParseError returns the *ParseError contained in err, if any.
func AsParseError(err error) (*ParseError, bool) {
	var parseErr *ParseError
	if errors.As(err, &parseErr) {
		return parseErr, true
	}
	return nil, false
}

func parseError(kind ErrorKind, offset int64, err error, detail string) *ParseError {
	return &ParseError{Kind: kind, Offset: offset, Detail: detail, Err: err}
}
