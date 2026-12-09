//go:build linux

package segmentpool

import (
	"errors"
	"os"
	"syscall"
)

func preallocateSegment(f *os.File, size int64) error {
	err := syscall.Fallocate(int(f.Fd()), 0, 0, size)
	if err == nil {
		return nil
	}
	if errors.Is(err, syscall.ENOTSUP) || errors.Is(err, syscall.EOPNOTSUPP) || errors.Is(err, syscall.ENOSYS) {
		if err := f.Truncate(size); err != nil {
			return err
		}
		return writeZeroFill(f, size)
	}
	return err
}
