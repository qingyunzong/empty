//go:build !linux

package segmentpool

import "os"

func preallocateSegment(f *os.File, size int64) error {
	if err := f.Truncate(size); err != nil {
		return err
	}
	return writeZeroFill(f, size)
}
