package sbe

import (
	"errors"
	"fmt"
)

// Sentinel errors allow callers to classify wire violations without depending
// on error text. Violation values wrap exactly one sentinel.
var (
	ErrTruncated       = errors.New("sbe: truncated byte stream")
	ErrHeader          = errors.New("sbe: invalid message header")
	ErrSchema          = errors.New("sbe: schema or template mismatch")
	ErrBlockLength     = errors.New("sbe: block length conflicts with template contract")
	ErrDimension       = errors.New("sbe: invalid repeating-group dimension")
	ErrOverflow        = errors.New("sbe: dimension or offset arithmetic overflow")
	ErrVarData         = errors.New("sbe: variable-length data exceeds message boundary")
	ErrDepth           = errors.New("sbe: nested group depth limit exceeded")
	ErrCapacity        = errors.New("sbe: fixed decoder capacity exceeded")
	ErrTrailing        = errors.New("sbe: trailing bytes after complete frame")
	ErrInvalidArgument = errors.New("sbe: invalid argument")
)

// Code is a stable machine-readable violation category.
type Code string

const (
	CodeTruncated       Code = "truncated"
	CodeHeader          Code = "header"
	CodeSchema          Code = "schema"
	CodeTemplate        Code = "template"
	CodeBlockLength     Code = "block-length"
	CodeDimension       Code = "dimension"
	CodeOverflow        Code = "overflow"
	CodeVarData         Code = "variable-data"
	CodeDepth           Code = "depth"
	CodeCapacity        Code = "capacity"
	CodeTrailing        Code = "trailing"
	CodeInvalidArgument Code = "invalid-argument"
)

// Violation describes a rejected byte stream at a concrete wire offset.
type Violation struct {
	Kind   error
	Code   Code
	Offset int
	Detail string
}

func (e *Violation) Error() string {
	if e.Detail == "" {
		return fmt.Sprintf("sbe: %s at offset %d", e.Code, e.Offset)
	}
	return fmt.Sprintf("sbe: %s at offset %d: %s", e.Code, e.Offset, e.Detail)
}

func (e *Violation) Unwrap() error { return e.Kind }

func violation(kind error, code Code, offset int, format string, args ...any) *Violation {
	return &Violation{
		Kind:   kind,
		Code:   code,
		Offset: offset,
		Detail: fmt.Sprintf(format, args...),
	}
}

// IsTruncated reports whether err indicates that more bytes were required.
func IsTruncated(err error) bool { return errors.Is(err, ErrTruncated) }
