package dedup

import "errors"

var (
	// ErrClosed is returned when an operation is attempted after Close.
	ErrClosed = errors.New("dedup: ledger is closed")

	// ErrLocked means another process holds the ledger directory lock.
	ErrLocked = errors.New("dedup: ledger directory is already in use")

	// ErrCorruptWAL means the WAL header is not recognizable. A damaged
	// record tail is handled by truncation and does not return this error.
	ErrCorruptWAL = errors.New("dedup: corrupt WAL header")

	// ErrCorruptSnapshot means no usable snapshot could be decoded.
	ErrCorruptSnapshot = errors.New("dedup: corrupt snapshot")

	// ErrIncompleteHistory means the available snapshot and WAL files have a
	// sequence gap. Continuing could re-admit an unexpired key, so Open
	// refuses instead of silently returning an incorrect state.
	ErrIncompleteHistory = errors.New("dedup: incomplete ledger history")

	// ErrKeyTooLarge is returned when a key cannot fit in a WAL record.
	ErrKeyTooLarge = errors.New("dedup: key is too large")
)
