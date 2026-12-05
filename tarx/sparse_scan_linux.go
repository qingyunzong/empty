//go:build linux

package tarx

import "os"

const (
	linuxSeekData = 3
	linuxSeekHole = 4
)

// ScanFileSegments uses Linux SEEK_DATA/SEEK_HOLE to avoid reading large
// zero holes. Filesystems or kernels without support fall back to block
// scanning.
func ScanFileSegments(file *os.File, size int64) ([]Segment, error) {
	position := int64(0)
	var segments []Segment
	for position < size {
		dataStart, err := file.Seek(position, linuxSeekData)
		if err != nil {
			return ScanBlockSegments(file, size, 4096)
		}
		if dataStart < 0 || dataStart >= size {
			break
		}
		holeEnd, err := file.Seek(dataStart, linuxSeekHole)
		if err != nil || holeEnd < dataStart {
			return ScanBlockSegments(file, size, 4096)
		}
		end := holeEnd
		if end > size {
			end = size
		}
		if end > dataStart {
			segments = append(segments, Segment{Offset: dataStart, Length: end - dataStart})
		}
		if end <= position {
			break
		}
		position = end
	}
	if err := ValidateSparseSegments(size, segments); err != nil {
		return nil, err
	}
	return segments, nil
}
