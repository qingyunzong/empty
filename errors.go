package mvcc

import "errors"

var (
	// ErrClosed is returned when an operation is attempted on a closed index.
	ErrClosed = errors.New("mvcc: index is closed")
	// ErrSnapshotClosed is returned when a snapshot or iterator is used after
	// it has been released.
	ErrSnapshotClosed = errors.New("mvcc: snapshot is closed")
	// ErrReadOnly is returned when a mutation is attempted on a read-only
	// index.
	ErrReadOnly = errors.New("mvcc: index is read-only")
	// ErrUnsupportedKey is returned for key types that cannot be represented
	// as an index key.
	ErrUnsupportedKey = errors.New("mvcc: unsupported key type")
	// ErrUnsupportedValue is returned for value types that cannot be
	// represented as an index value.
	ErrUnsupportedValue = errors.New("mvcc: unsupported value type")
	// ErrInvalidPath is returned when a persistence path cannot be used as an
	// index directory.
	ErrInvalidPath = errors.New("mvcc: invalid persistence path")
	// ErrNotPersistent is returned by durability operations on an in-memory
	// index.
	ErrNotPersistent = errors.New("mvcc: index is not persistent")
	// ErrCorrupt is returned when neither the checkpoint nor the WAL contains
	// a recoverable state.
	ErrCorrupt = errors.New("mvcc: persistent state is corrupt")
)
