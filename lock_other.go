//go:build !unix && !windows

package compilecache

import "os"

func acquireDirectoryLock(file *os.File) error { return nil }

func releaseDirectoryLock(file *os.File) error { return nil }
