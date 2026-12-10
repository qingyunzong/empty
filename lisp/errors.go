package lisp

import "fmt"

// FrameError describes a malformed LISP frame and the absolute stream offset
// at which the offending frame starts. Offset is relative to the start of the
// underlying byte stream (for DecodeFrame, where no stream position exists,
// Offset is always zero).
type FrameError struct {
	// Offset is the absolute stream offset of the first byte of the frame
	// that failed validation.
	Offset int64
	// Kind classifies the validation failure.
	Kind ErrorKind
	// Detail carries a human readable explanation.
	Detail string
}

// ErrorKind enumerates the classes of validation failures.
type ErrorKind uint8

const (
	KindUnknownMessageType ErrorKind = iota + 1
	KindTruncated
	KindBadCount
	KindBadAFI
	KindBadMask
	KindBadFlags
	KindBadHeader
	KindNestingLimit
	KindMemoryLimit
	KindTrailingBytes
)

// Error implements the error interface.
func (e *FrameError) Error() string {
	return fmt.Sprintf("lisp: %s at frame offset %d: %s", e.Kind, e.Offset, e.Detail)
}

// String returns a stable, human readable name for the error kind.
func (k ErrorKind) String() string {
	switch k {
	case KindUnknownMessageType:
		return "unknown message type"
	case KindTruncated:
		return "truncated frame"
	case KindBadCount:
		return "invalid record/locator count"
	case KindBadAFI:
		return "unsupported or invalid address family"
	case KindBadMask:
		return "prefix mask length exceeds address width"
	case KindBadFlags:
		return "invalid flag combination"
	case KindBadHeader:
		return "invalid outer or inner header"
	case KindNestingLimit:
		return "encapsulation nesting limit exceeded"
	case KindMemoryLimit:
		return "decoder memory limit exceeded"
	case KindTrailingBytes:
		return "unexpected trailing bytes"
	default:
		return "unknown error"
	}
}

func frameError(kind ErrorKind, detail string) *FrameError {
	return &FrameError{Kind: kind, Detail: detail}
}

func frameErrorf(kind ErrorKind, format string, args ...any) *FrameError {
	return &FrameError{Kind: kind, Detail: fmt.Sprintf(format, args...)}
}
