package delayidx

import "errors"

var (
	ErrClosed          = errors.New("delayidx: index is closed")
	ErrEmptyID         = errors.New("delayidx: empty message id")
	ErrDuplicate       = errors.New("delayidx: message id is already active")
	ErrTooFar          = errors.New("delayidx: deadline is beyond the wheel horizon")
	ErrPayloadTooLarge = errors.New("delayidx: payload is too large")
	ErrRecordTooLarge  = errors.New("delayidx: record is too large")
	ErrWALFull         = errors.New("delayidx: write-ahead log is full")
	ErrCorrupt         = errors.New("delayidx: corrupt persistent state")
	ErrLocked          = errors.New("delayidx: directory is already in use")
)
