//go:build linux

package dedup

import (
	"os"
	"syscall"
)

// syncFileData flushes file data and the metadata required to read it. For an
// append-only WAL, fdatasync avoids unrelated metadata work done by fsync.
func syncFileData(f *os.File) error {
	return syscall.Fdatasync(int(f.Fd()))
}
