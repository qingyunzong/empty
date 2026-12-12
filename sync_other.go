//go:build !linux

package taskstate

import "os"

func syncData(f *os.File) error { return f.Sync() }
