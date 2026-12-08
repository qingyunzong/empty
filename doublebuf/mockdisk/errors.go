package mockdisk

import "errors"

// ErrTransient models a recoverable disk hiccup; the flusher is expected to
// retry the operation with backoff.
var ErrTransient = errors.New("mockdisk: transient disk error")

// ErrStale models an operation against a handle invalidated by power loss,
// or any IO while the disk is powered off.
var ErrStale = errors.New("mockdisk: handle invalidated by power loss")

// ErrNotExist models a missing file.
var ErrNotExist = errors.New("mockdisk: file does not exist")
