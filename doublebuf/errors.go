package doublebuf

import "errors"

// ErrStoreClosed is returned when a write reaches a store that has started
// shutting down, or when a blocked writer is released by Close.
var ErrStoreClosed = errors.New("doublebuf: store is closed")

// ErrKeyTooLarge is returned when a key exceeds the 64KiB frame limit.
var ErrKeyTooLarge = errors.New("doublebuf: key exceeds 64KiB limit")

// ErrValueTooLarge is returned when a value exceeds the 4GiB frame limit.
var ErrValueTooLarge = errors.New("doublebuf: value exceeds 4GiB limit")

// errStopped is used internally to signal the flusher that shutdown began
// while a batch write was being retried.
var errStopped = errors.New("doublebuf: flusher stopped")
