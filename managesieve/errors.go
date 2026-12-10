package managesieve

import (
	"errors"
	"fmt"
)

// Sentinel errors returned by the streaming codec. They are stable and safe to
// compare with errors.Is.
var (
	// ErrNeedMoreData reports that the available bytes do not yet contain a
	// complete protocol element. It is never wrapped in a ParseError.
	ErrNeedMoreData = errors.New("managesieve: incomplete data, need more bytes")

	ErrEmptyLine          = errors.New("managesieve: empty line is not allowed")
	ErrUnexpectedSpace    = errors.New("managesieve: unexpected space")
	ErrBareCR             = errors.New("managesieve: bare CR not followed by LF")
	ErrBareLF             = errors.New("managesieve: bare LF without preceding CR")
	ErrIllegalAtom        = errors.New("managesieve: illegal atom byte")
	ErrIllegalQuoteChar   = errors.New("managesieve: illegal character in quoted string")
	ErrBadEscape          = errors.New("managesieve: invalid quoted string escape (only \\\" and \\\\ allowed)")
	ErrUnterminatedString = errors.New("managesieve: unterminated quoted string")
	ErrInvalidUTF8        = errors.New("managesieve: invalid UTF-8 sequence")
	ErrUnexpectedParen    = errors.New("managesieve: unexpected closing parenthesis")
	ErrNestedList         = errors.New("managesieve: nested response-code lists are not allowed")
	ErrUnclosedList       = errors.New("managesieve: unterminated response-code list")
	ErrUnclosedLiteral    = errors.New("managesieve: stream ended before literal data completed")
	ErrUnexpectedEOF      = errors.New("managesieve: stream ended in the middle of a protocol element")

	ErrLiteralOverflow   = errors.New("managesieve: literal size declaration overflows uint64")
	ErrLiteralZero       = errors.New("managesieve: malformed literal, missing size digits")
	ErrLiteralSign       = errors.New("managesieve: literal size must not contain a leading sign")
	ErrLiteralLeadingZero = errors.New("managesieve: literal size must not have a leading zero")
	ErrLiteralBadChar    = errors.New("managesieve: malformed literal size declaration")
	ErrLiteralNoCRLF     = errors.New("managesieve: literal header must be terminated by CRLF")
	ErrLiteralTooLarge   = errors.New("managesieve: literal exceeds configured maximum size")
	ErrLineTooLong       = errors.New("managesieve: control line exceeds configured maximum length")
)

// ParseError associates a parse failure with the absolute byte offset of the
// offending byte in the connection stream. The offset is independent of how
// the bytes were chunked between Write calls, which is what makes byte-at-a-
// time and whole-buffer feeding report identical error positions.
type ParseError struct {
	Offset int64
	Line   int
	Err    error
}

func (e *ParseError) Error() string {
	return fmt.Sprintf("%s at byte %d (line %d)", e.Err.Error(), e.Offset, e.Line)
}

func (e *ParseError) Unwrap() error { return e.Err }

func parseError(offset int64, line int, err error) *ParseError {
	return &ParseError{Offset: offset, Line: line, Err: err}
}
