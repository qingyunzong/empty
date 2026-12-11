//go:build !linux

package dedup

import "os"

func syncFileData(f *os.File) error { return f.Sync() }
