package fix44

import (
	"errors"
	"fmt"
	"io"
	"strings"
)

// ErrNeedMore is returned by StreamDecoder.Next when a complete frame has not
// yet arrived. It is a normal streaming state, not a protocol violation.
var ErrNeedMore = errors.New("fix44: need more bytes to complete FIX frame")

// ErrClosed is returned by Write after the stream decoder has been closed.
var ErrClosed = errors.New("fix44: stream decoder is closed")

// ErrProtocol wraps all strict FIX protocol violations.
var ErrProtocol = errors.New("fix44: FIX protocol violation")

// ErrChecksum wraps checksum validation failures.
var ErrChecksum = errors.New("fix44: checksum mismatch")

// ErrorCode identifies the class of a strict codec or framing error.
type ErrorCode int

const (
	// CodeInvalid is the fallback error code.
	CodeInvalid ErrorCode = iota
	// CodeMissingBeginString means the mandatory 8=FIX.4.4 SOH prefix is absent.
	CodeMissingBeginString
	// CodeInvalidBeginString means tag 8 is present but unsupported or malformed.
	CodeInvalidBeginString
	// CodeMissingBodyLength means tag 9 or its digits cannot be found.
	CodeMissingBodyLength
	// CodeInvalidBodyLength means tag 9 is not a non-negative decimal integer.
	CodeInvalidBodyLength
	// CodeFrameTooLarge means a declared length exceeds the configured limit.
	CodeFrameTooLarge
	// CodeTruncatedFrame means the available bytes end before a frame/field ends.
	CodeTruncatedFrame
	// CodeLengthMismatch means tag 9 does not leave a valid tag 10 location.
	CodeLengthMismatch
	// CodeChecksumPosition means the bytes at the tag-9-derived position are not 10=.
	CodeChecksumPosition
	// CodeInvalidChecksum means tag 10 is not a three-digit checksum field.
	CodeInvalidChecksum
	// CodeChecksumMismatch means the computed modulo-256 checksum differs.
	CodeChecksumMismatch
	// CodeInvalidField means a tag=value SOH field is malformed.
	CodeInvalidField
	// CodeBinaryLength means the 95/96 or 212/213 length-data pair is invalid.
	CodeBinaryLength
	// CodeTrailingData means a strict one-frame decode contains bytes after tag 10.
	CodeTrailingData
)

// String returns the stable textual name of the error code.
func (c ErrorCode) String() string {
	switch c {
	case CodeMissingBeginString:
		return "missing-begin-string"
	case CodeInvalidBeginString:
		return "invalid-begin-string"
	case CodeMissingBodyLength:
		return "missing-body-length"
	case CodeInvalidBodyLength:
		return "invalid-body-length"
	case CodeFrameTooLarge:
		return "frame-too-large"
	case CodeTruncatedFrame:
		return "truncated-frame"
	case CodeLengthMismatch:
		return "length-checksum-position-mismatch"
	case CodeChecksumPosition:
		return "invalid-checksum-position"
	case CodeInvalidChecksum:
		return "invalid-checksum"
	case CodeChecksumMismatch:
		return "checksum-mismatch"
	case CodeInvalidField:
		return "invalid-field"
	case CodeBinaryLength:
		return "binary-length-mismatch"
	case CodeTrailingData:
		return "trailing-data"
	default:
		return "invalid"
	}
}

// ProtocolError describes a rejected FIX frame or stream candidate.
type ProtocolError struct {
	// Code is the stable machine-readable error class.
	Code ErrorCode
	// Offset is the zero-based byte offset related to the error, or -1.
	Offset int
	// Tag is the FIX tag related to the error, or zero when not applicable.
	Tag int
	// Detail is a human-readable explanation.
	Detail string
	// Err is an optional wrapped sentinel, such as ErrChecksum.
	Err error
}

// Error implements error.
func (e *ProtocolError) Error() string {
	var builder strings.Builder
	builder.WriteString("fix44: ")
	builder.WriteString(e.Code.String())
	if e.Offset >= 0 {
		fmt.Fprintf(&builder, " at offset %d", e.Offset)
	}
	if e.Tag != 0 {
		fmt.Fprintf(&builder, " tag %d", e.Tag)
	}
	if e.Detail != "" {
		builder.WriteString(": ")
		builder.WriteString(e.Detail)
	}
	if e.Err != nil {
		fmt.Fprintf(&builder, " (%v)", e.Err)
	}
	return builder.String()
}

// Unwrap exposes the wrapped sentinel error.
func (e *ProtocolError) Unwrap() error {
	if e.Err != nil {
		return e.Err
	}
	return ErrProtocol
}

func protocolError(code ErrorCode, offset, tag int, detail string) *ProtocolError {
	return &ProtocolError{
		Code:   code,
		Offset: offset,
		Tag:    tag,
		Detail: detail,
		Err:    ErrProtocol,
	}
}

func truncatedError(offset int, detail string) *ProtocolError {
	return &ProtocolError{
		Code:   CodeTruncatedFrame,
		Offset: offset,
		Detail: detail,
		Err:    io.ErrUnexpectedEOF,
	}
}
