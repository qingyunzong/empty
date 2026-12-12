package tsrange

import "errors"

var (
	// ErrClosed is returned when an operation uses a closed Store.
	ErrClosed = errors.New("tsrange: store is closed")
	// ErrInvalidOptions is returned for invalid Open options or query bounds.
	ErrInvalidOptions = errors.New("tsrange: invalid options")
	// ErrInvalidRecord is returned when a Record cannot be encoded.
	ErrInvalidRecord = errors.New("tsrange: invalid record")
	// ErrCorruptFrame is returned when a committed frame fails structural or
	// checksum validation. Recovery normally truncates at the first bad frame.
	ErrCorruptFrame = errors.New("tsrange: corrupt frame")
)
