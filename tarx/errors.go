package tarx

import (
	"errors"
	"fmt"
)

var (
	// ErrInvalidHeader indicates a structurally invalid 512-byte tar header.
	ErrInvalidHeader = errors.New("tarx: invalid tar header")
	// ErrChecksum indicates that neither unsigned nor signed checksum matched.
	ErrChecksum = errors.New("tarx: header checksum mismatch")
	// ErrTruncated indicates that the archive ended before a complete block/payload.
	ErrTruncated = errors.New("tarx: truncated tar archive")
	// ErrFieldTooLong indicates that a fixed USTAR field cannot hold a value.
	ErrFieldTooLong = errors.New("tarx: USTAR field too long")
	// ErrPAXRecord indicates that a PAX key/value record is malformed.
	ErrPAXRecord = errors.New("tarx: invalid PAX record")
	// ErrPathTraversal indicates an archive name escapes the extraction root.
	ErrPathTraversal = errors.New("tarx: unsafe archive path")
	// ErrSparseLayout indicates an invalid PAX Sparse 1.0 map.
	ErrSparseLayout = errors.New("tarx: invalid sparse map")
	// ErrRandomAccess indicates that the underlying stream cannot seek/read at offsets.
	ErrRandomAccess = errors.New("tarx: random access is unavailable")
	// ErrNotSparse indicates that an entry does not contain a sparse layout.
	ErrNotSparse = errors.New("tarx: entry is not sparse")
	// ErrClosedWriter indicates use of a closed Writer.
	ErrClosedWriter = errors.New("tarx: writer is closed")
)

// PathError describes an archive path rejected by the safe extraction policy.
type PathError struct {
	Path   string
	Reason string
}

func (e *PathError) Error() string {
	if e.Reason == "" {
		return fmt.Sprintf("%s: %q", ErrPathTraversal, e.Path)
	}
	return fmt.Sprintf("%s: %q: %s", ErrPathTraversal, e.Path, e.Reason)
}

func (e *PathError) Unwrap() error { return ErrPathTraversal }

// SparseError describes an invalid sparse interval or map.
type SparseError struct {
	Reason string
	Offset int64
	Length int64
}

func (e *SparseError) Error() string {
	return fmt.Sprintf("%s: %s (offset=%d length=%d)", ErrSparseLayout, e.Reason, e.Offset, e.Length)
}

func (e *SparseError) Unwrap() error { return ErrSparseLayout }
