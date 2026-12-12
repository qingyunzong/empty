//go:build linux

package taskstate

import (
	"errors"
	"os"
	"syscall"
)

func syncData(f *os.File) error {
	err := syscall.Fdatasync(int(f.Fd()))
	if errors.Is(err, syscall.EINVAL) || errors.Is(err, syscall.ENOSYS) {
		return f.Sync()
	}
	return err
}
