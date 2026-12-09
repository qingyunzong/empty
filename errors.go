package segmentpool

import "errors"

var (
	// ErrClosed is returned by operations on a closed Pool.
	ErrClosed = errors.New("segmentpool: pool is closed")

	// ErrLocked is returned when another Pool already holds the root lock.
	ErrLocked = errors.New("segmentpool: root is locked by another writer")

	// ErrNoSpare is returned by rollover when RequirePrewarmed is set and no
	// ready spare became available within SpareWait.
	ErrNoSpare = errors.New("segmentpool: no prewarmed spare available")

	// ErrRecordTooLarge is returned when a record cannot fit in an empty
	// segment.
	ErrRecordTooLarge = errors.New("segmentpool: record is larger than a segment")
)
