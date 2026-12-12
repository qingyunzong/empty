//go:build !linux && !darwin && !freebsd && !netbsd && !openbsd

package configstore

import "os"

// File locking is a best-effort no-op on unsupported platforms. The supported
// deployment target for this package is Linux.
func acquireFileLock(_ *os.File) error { return nil }

func releaseFileLock(_ *os.File) error { return nil }
