package backupguard

import "errors"

var (
	// ErrInvalidCheckpoint is returned when a checkpoint violates the
	// contiguous sequence and hash anchor invariant.
	ErrInvalidCheckpoint = errors.New("backupguard: invalid checkpoint")

	// ErrSegmentNotFound is returned when a requested segment has been
	// removed or was never published.
	ErrSegmentNotFound = errors.New("backupguard: segment not found")

	// ErrSegmentHashMismatch indicates that a segment's committed hash does
	// not match its canonical content.
	ErrSegmentHashMismatch = errors.New("backupguard: segment hash mismatch")

	// ErrAnchorMismatch indicates that a segment does not link to the
	// checkpoint's previous hash anchor.
	ErrAnchorMismatch = errors.New("backupguard: checkpoint anchor mismatch")

	// ErrCheckpointGap indicates that a cursor confirmation skips or repeats
	// a contiguous segment position.
	ErrCheckpointGap = errors.New("backupguard: checkpoint sequence gap")

	// ErrCursorExists is returned when a cursor ID is already registered.
	ErrCursorExists = errors.New("backupguard: retention cursor already registered")

	// ErrCursorNotFound is returned when an unknown cursor ID is used.
	ErrCursorNotFound = errors.New("backupguard: retention cursor not found")

	// ErrCheckpointNotFound is returned by a checkpoint store when no durable
	// checkpoint exists for a cursor.
	ErrCheckpointNotFound = errors.New("backupguard: checkpoint not found")

	// ErrRegistrationBusy is returned by a non-blocking registration attempt
	// when the cursor's registration lock is already held.
	ErrRegistrationBusy = errors.New("backupguard: cursor registration busy")

	// ErrCaughtUp is returned by a one-shot backup run when no next segment
	// is currently available.
	ErrCaughtUp = errors.New("backupguard: backup caught up with log")

	// ErrSinkDisconnected is the sentinel used by fault-injecting sinks and
	// may be used by production sinks to report a reconnectable failure.
	ErrSinkDisconnected = errors.New("backupguard: sink connection disconnected")

	// ErrSegmentConflict is returned when an existing remote segment has
	// different immutable content for the same sequence.
	ErrSegmentConflict = errors.New("backupguard: remote segment conflict")
)

// HoleError describes a missing contiguous segment in a remote replica.
type HoleError struct {
	Seq uint64
}

func (e *HoleError) Error() string {
	return "backupguard: remote replica has a hole at segment " + formatUint64(e.Seq)
}

// AnchorError describes a broken hash chain at a sequence.
type AnchorError struct {
	Seq              uint64
	ExpectedPrevHash Hash
	ActualPrevHash   Hash
}

func (e *AnchorError) Error() string {
	return "backupguard: anchor mismatch at segment " + formatUint64(e.Seq)
}

func formatUint64(value uint64) string {
	if value == 0 {
		return "0"
	}
	var buffer [20]byte
	index := len(buffer)
	for value > 0 {
		index--
		buffer[index] = byte('0' + value%10)
		value /= 10
	}
	return string(buffer[index:])
}
