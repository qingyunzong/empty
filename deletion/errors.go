package deletion

import "errors"

// Sentinel errors. Callers can use errors.Is to distinguish them.
var (
	// errTornRecord means a frame header promised more bytes than the file
	// currently holds. It is only legal at end-of-log, where recovery truncates
	// the partial frame; anywhere else it indicates lost writes.
	errTornRecord = errors.New("deletion: torn WAL record at end of log")

	// errCorruptRecord means a fully framed record failed its CRC check.
	errCorruptRecord = errors.New("deletion: WAL record CRC mismatch")

	// errCorruptPayload means a structurally valid frame carried a payload that
	// cannot be decoded, for example an unaligned row-id stream.
	errCorruptPayload = errors.New("deletion: malformed record payload")

	// errCorruptSnapshot means an on-disk snapshot failed validation.
	errCorruptSnapshot = errors.New("deletion: snapshot file corrupt")

	// errVersionMismatch means a WAL record carries a block version older than
	// the bitmap version already recovered, i.e. log and data block fell out of
	// alignment and the store refuses to silently resurrect rows.
	errVersionMismatch = errors.New("deletion: WAL/bitmap block version mismatch")

	// errStoreFaulted means an earlier I/O failure already poisoned the store;
	// mutating calls are rejected until the process reopens and replays.
	errStoreFaulted = errors.New("deletion: store faulted by previous I/O error")

	// ErrStoreClosed is returned when a closed store is used.
	ErrStoreClosed = errors.New("deletion: store is closed")

	// ErrInvalidArgument is returned for obviously invalid caller input.
	ErrInvalidArgument = errors.New("deletion: invalid argument")
)
