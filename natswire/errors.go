package natswire

import (
	"errors"
	"fmt"
)

// ErrorKind classifies every protocol-level rejection produced by the
// decoder. It is stable across input fragmentation: the same byte stream
// always fails with the same kind at the same offset, regardless of how
// the bytes are chunked between Feed calls.
type ErrorKind int

const (
	// KindUnknown is the zero value and is never returned.
	KindUnknown ErrorKind = iota
	// KindControlLineTooLong means a control line exceeded MaxControlLine.
	KindControlLineTooLong
	// KindMalformed means a control line is structurally invalid
	// (bad token count, stray spaces, unprintable bytes, ...).
	KindMalformed
	// KindUnknownOperation means the leading verb is not a NATS operation.
	KindUnknownOperation
	// KindInvalidJSON means a CONNECT/INFO argument is not valid JSON.
	KindInvalidJSON
	// KindBadSubject means a subject violates the dot-token grammar.
	KindBadSubject
	// KindWildcardNotAllowed means '*' or '>' appears on a publish-side
	// operation (PUB/HPUB/MSG/HMSG) where wildcards are forbidden.
	KindWildcardNotAllowed
	// KindBadLength means a length/count field contains non-decimal bytes.
	KindBadLength
	// KindNegativeLength means a length field carries a leading minus sign.
	KindNegativeLength
	// KindHeaderExceedsTotal means HPUB/HMSG header length > total length.
	KindHeaderExceedsTotal
	// KindMissingCRLF means an expected CRLF delimiter is absent.
	KindMissingCRLF
	// KindPayloadTooLarge means a declared payload exceeds MaxPayload.
	KindPayloadTooLarge
	// KindBufferLimit means the per-connection buffer would exceed
	// MaxBuffer while waiting for an incomplete frame.
	KindBufferLimit
)

// Sentinel errors allow errors.Is style classification of both decoder
// rejections and encoder validation failures.
var (
	ErrControlLineTooLong = errors.New("natswire: control line exceeds configured limit")
	ErrMalformed          = errors.New("natswire: malformed control line")
	ErrUnknownOperation   = errors.New("natswire: unknown protocol operation")
	ErrInvalidJSON        = errors.New("natswire: invalid JSON payload")
	ErrBadSubject         = errors.New("natswire: invalid subject")
	ErrWildcardNotAllowed = errors.New("natswire: wildcard subject not allowed on this operation")
	ErrBadLength          = errors.New("natswire: numeric field must be decimal digits")
	ErrNegativeLength     = errors.New("natswire: numeric field must not be negative")
	ErrHeaderExceedsTotal = errors.New("natswire: header length exceeds total length")
	ErrMissingCRLF        = errors.New("natswire: expected CRLF delimiter")
	ErrPayloadTooLarge    = errors.New("natswire: declared payload exceeds configured limit")
	ErrBufferLimit        = errors.New("natswire: connection buffer exceeds configured limit")
)

func kindBaseError(kind ErrorKind) error {
	switch kind {
	case KindControlLineTooLong:
		return ErrControlLineTooLong
	case KindMalformed:
		return ErrMalformed
	case KindUnknownOperation:
		return ErrUnknownOperation
	case KindInvalidJSON:
		return ErrInvalidJSON
	case KindBadSubject:
		return ErrBadSubject
	case KindWildcardNotAllowed:
		return ErrWildcardNotAllowed
	case KindBadLength:
		return ErrBadLength
	case KindNegativeLength:
		return ErrNegativeLength
	case KindHeaderExceedsTotal:
		return ErrHeaderExceedsTotal
	case KindMissingCRLF:
		return ErrMissingCRLF
	case KindPayloadTooLarge:
		return ErrPayloadTooLarge
	case KindBufferLimit:
		return ErrBufferLimit
	default:
		return ErrMalformed
	}
}

// ProtocolError is the only error type returned by Decoder.Feed. It records
// the classification, the operation being parsed (OpUnknown if the verb
// itself could not be decoded) and the absolute byte offset in the
// cumulative input stream at which the rejected frame starts.
type ProtocolError struct {
	Kind   ErrorKind
	Op     Op
	Offset int64
	base   error
	detail string
}

func (e *ProtocolError) Error() string {
	if e.detail == "" {
		return fmt.Sprintf("%s (op=%s, offset=%d)", e.base.Error(), e.Op, e.Offset)
	}
	return fmt.Sprintf("%s: %s (op=%s, offset=%d)", e.base.Error(), e.detail, e.Op, e.Offset)
}

// Unwrap exposes the matching sentinel so errors.Is(pe, ErrBadLength) works.
func (e *ProtocolError) Unwrap() error { return e.base }
