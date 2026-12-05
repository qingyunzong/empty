//go:build !linux

package tarx

import "os"

func ScanFileSegments(file *os.File, size int64) ([]Segment, error) {
	return ScanBlockSegments(file, size, 4096)
}
