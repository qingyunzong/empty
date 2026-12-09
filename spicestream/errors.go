package spicestream

import (
	"errors"
	"fmt"
)

var (
	ErrInvalidFrame      = errors.New("spicestream: invalid SPICE frame")
	ErrFrameTooLarge     = errors.New("spicestream: frame size exceeds configured limit")
	ErrShortHeader       = errors.New("spicestream: truncated frame header")
	ErrShortBody         = errors.New("spicestream: truncated frame body")
	ErrSubList           = errors.New("spicestream: invalid SpiceSubMessageList")
	ErrSubListCycle      = errors.New("spicestream: sub-list offset aliases or cycles")
	ErrMessageMismatch   = errors.New("spicestream: channel and message type do not match")
	ErrInvalidArgument   = errors.New("spicestream: invalid argument")
	ErrUnsupportedFormat = errors.New("spicestream: unsupported header format")
)

type FrameError struct {
	Op     string
	Offset uint64
	Size   uint64
	Limit  uint64
	Err    error
}

func (e *FrameError) Error() string {
	msg := "spicestream: " + e.Op
	if e.Offset != 0 || e.Size != 0 || e.Limit != 0 {
		msg += fmt.Sprintf(" (offset=%d size=%d limit=%d)", e.Offset, e.Size, e.Limit)
	}
	if e.Err != nil {
		msg += ": " + e.Err.Error()
	}
	return msg
}

func (e *FrameError) Unwrap() error {
	return e.Err
}

func frameError(op string, err error) error {
	return &FrameError{Op: op, Err: err}
}

func frameBoundsError(op string, offset, size, limit uint64, err error) error {
	return &FrameError{Op: op, Offset: offset, Size: size, Limit: limit, Err: err}
}
