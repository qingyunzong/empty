package taskstate

import "errors"

var (
	ErrClosed           = errors.New("taskstate: store is closed")
	ErrLocked           = errors.New("taskstate: WAL is locked by another store")
	ErrNotFound         = errors.New("taskstate: task not found")
	ErrExists           = errors.New("taskstate: task already exists")
	ErrNoPending        = errors.New("taskstate: no pending or expired task")
	ErrLeaseLost        = errors.New("taskstate: lease is no longer owned by this executor")
	ErrLeaseExpired     = errors.New("taskstate: lease has expired")
	ErrTerminal         = errors.New("taskstate: task is in a terminal state")
	ErrCommitConflict   = errors.New("taskstate: task was already committed with a different result")
	ErrCorrupt          = errors.New("taskstate: corrupt persistent data")
	ErrInvalid          = errors.New("taskstate: invalid argument")
	ErrRecordTooLarge   = errors.New("taskstate: record exceeds maximum size")
	ErrSequenceOverflow = errors.New("taskstate: WAL sequence overflow")
)

// ErrNoTask is kept as an alias for callers that use the shorter name.
var ErrNoTask = ErrNoPending
