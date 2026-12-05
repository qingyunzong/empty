package tarx

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"sort"
	"strconv"
	"strings"
)

// Segment is one stored non-zero extent in a sparse logical file. Offset is
// the logical offset in the reconstructed image; Length is the number of bytes
// stored consecutively in the tar sparse data area.
type Segment struct {
	Offset int64
	Length int64
}

// SparseLayout is a validated PAX Sparse 1.0 map.
type SparseLayout struct {
	RealSize int64
	Segments []Segment

	// MapBlocks is the number of 512-byte blocks consumed by the textual map
	// before stored segment data begins.
	MapBlocks int

	intervals []logicalInterval
}

type logicalInterval struct {
	start      int64
	end        int64
	data       bool
	segmentIdx int
}

// EncodeSparseMap encodes the GNU PAX Sparse 1.0 textual map. The first line
// is the number of (offset,length) pairs, including the terminal
// (realsize,0) sentinel. Each pair is two decimal lines.
func EncodeSparseMap(segments []Segment, realSize int64) ([]byte, error) {
	if err := ValidateSparseSegments(realSize, segments); err != nil {
		return nil, err
	}
	var builder strings.Builder
	pairCount := len(segments) + 1
	fmt.Fprintf(&builder, "%d\n", pairCount)
	for _, segment := range segments {
		fmt.Fprintf(&builder, "%d\n%d\n", segment.Offset, segment.Length)
	}
	fmt.Fprintf(&builder, "%d\n0\n", realSize)
	return []byte(builder.String()), nil
}

// ValidateSparseSegments rejects out-of-bounds, unsorted and overlapping
// extents. Adjacent extents are allowed because they do not overlap.
func ValidateSparseSegments(realSize int64, segments []Segment) error {
	if realSize < 0 {
		return &SparseError{Reason: "negative real size", Offset: 0, Length: realSize}
	}
	var previous Segment
	havePrevious := false
	for i, segment := range segments {
		if segment.Offset < 0 || segment.Length < 0 {
			return &SparseError{Reason: "negative interval", Offset: segment.Offset, Length: segment.Length}
		}
		if segment.Offset > realSize {
			return &SparseError{Reason: "offset beyond real size", Offset: segment.Offset, Length: segment.Length}
		}
		if segment.Length > realSize-segment.Offset {
			return &SparseError{Reason: "interval extends beyond real size", Offset: segment.Offset, Length: segment.Length}
		}
		if segment.Length == 0 {
			continue
		}
		if havePrevious {
			if segment.Offset < previous.Offset {
				return &SparseError{Reason: "segments are not sorted by offset", Offset: segment.Offset, Length: segment.Length}
			}
			previousEnd := previous.Offset + previous.Length
			if segment.Offset < previousEnd {
				return &SparseError{
					Reason: fmt.Sprintf("overlaps previous segment ending at %d", previousEnd),
					Offset: segment.Offset, Length: segment.Length,
				}
			}
		}
		previous = segment
		havePrevious = true
		_ = i
	}
	return nil
}

// BuildSparseLayout validates raw map pairs and builds the logical interval
// plan used by both random and sequential readers.
func BuildSparseLayout(realSize int64, pairs []Segment) (*SparseLayout, error) {
	if realSize < 0 {
		return nil, &SparseError{Reason: "negative real size", Length: realSize}
	}
	layout := &SparseLayout{RealSize: realSize}
	for _, pair := range pairs {
		if pair.Length == 0 {
			continue
		}
		layout.Segments = append(layout.Segments, pair)
	}
	if err := ValidateSparseSegments(realSize, layout.Segments); err != nil {
		return nil, err
	}
	layout.buildIntervals()
	return layout, nil
}

func (l *SparseLayout) buildIntervals() {
	l.intervals = nil
	cursor := int64(0)
	for index, segment := range l.Segments {
		if segment.Offset > cursor {
			l.intervals = append(l.intervals, logicalInterval{start: cursor, end: segment.Offset})
		}
		l.intervals = append(l.intervals, logicalInterval{
			start:      segment.Offset,
			end:        segment.Offset + segment.Length,
			data:       true,
			segmentIdx: index,
		})
		cursor = segment.Offset + segment.Length
	}
	if cursor < l.RealSize {
		l.intervals = append(l.intervals, logicalInterval{start: cursor, end: l.RealSize})
	}
	if len(l.intervals) == 0 {
		l.intervals = append(l.intervals, logicalInterval{start: 0, end: l.RealSize})
	}
}

// StoredBytes returns the total number of payload bytes occupied by extents.
func (l *SparseLayout) StoredBytes() (int64, error) {
	var total int64
	for _, segment := range l.Segments {
		if total > (1<<63-1)-segment.Length {
			return 0, &SparseError{Reason: "stored length overflows int64"}
		}
		total += segment.Length
	}
	return total, nil
}

// MapRegionLength returns the block-aligned size occupied by the map itself.
func (l *SparseLayout) MapRegionLength() int64 {
	return int64(l.MapBlocks) * BlockSize
}

// StoredOffset returns the payload-relative offset of a segment's data.
func (l *SparseLayout) StoredOffset(segmentIndex int) int64 {
	offset := l.MapRegionLength()
	for i := 0; i < segmentIndex && i < len(l.Segments); i++ {
		offset += l.Segments[i].Length
	}
	return offset
}

func (l *SparseLayout) intervalAt(position int64) logicalInterval {
	index := sort.Search(len(l.intervals), func(i int) bool {
		return l.intervals[i].end > position
	})
	if index >= len(l.intervals) {
		return l.intervals[len(l.intervals)-1]
	}
	return l.intervals[index]
}

// ReadAt reconstructs bytes at a logical offset from an io.ReaderAt covering
// the complete sparse member payload (map plus stored extents). Zero holes
// are generated without reading archive data.
func (l *SparseLayout) ReadAt(ra io.ReaderAt, p []byte, offset int64) (int, error) {
	if offset < 0 {
		return 0, fmt.Errorf("%w: negative logical offset %d", ErrSparseLayout, offset)
	}
	if offset >= l.RealSize {
		return 0, io.EOF
	}
	wanted := int64(len(p))
	if wanted > l.RealSize-offset {
		wanted = l.RealSize - offset
		p = p[:wanted]
	}
	total := 0
	for len(p) > 0 {
		interval := l.intervalAt(offset)
		chunkLength := minInt64(int64(len(p)), interval.end-offset)
		if chunkLength <= 0 {
			return total, fmt.Errorf("%w: empty interval at %d", ErrSparseLayout, offset)
		}
		if !interval.data {
			for i := 0; i < int(chunkLength); i++ {
				p[i] = 0
			}
			total += int(chunkLength)
			offset += chunkLength
			p = p[chunkLength:]
			continue
		}
		segment := l.Segments[interval.segmentIdx]
		within := offset - segment.Offset
		storedOffset := l.StoredOffset(interval.segmentIdx) + within
		n, err := ra.ReadAt(p[:chunkLength], storedOffset)
		total += n
		offset += int64(n)
		p = p[n:]
		if err != nil {
			return total, err
		}
		if int64(n) != chunkLength {
			return total, io.ErrUnexpectedEOF
		}
	}
	return total, nil
}

// SparseReader is an io.ReaderAt plus seekable streaming reader for a
// reconstructed sparse file.
type SparseReader struct {
	ra     io.ReaderAt
	layout *SparseLayout
	pos    int64
}

// NewSparseReader creates a random-access reconstructor. The ReaderAt must
// address the sparse member payload from its first map block.
func NewSparseReader(ra io.ReaderAt, layout *SparseLayout) *SparseReader {
	return &SparseReader{ra: ra, layout: layout}
}

func (r *SparseReader) ReadAt(p []byte, offset int64) (int, error) {
	return r.layout.ReadAt(r.ra, p, offset)
}

func (r *SparseReader) Read(p []byte) (int, error) {
	if r.pos >= r.layout.RealSize {
		return 0, io.EOF
	}
	n, err := r.layout.ReadAt(r.ra, p, r.pos)
	r.pos += int64(n)
	if errors.Is(err, io.EOF) && n > 0 {
		return n, nil
	}
	return n, err
}

func (r *SparseReader) Seek(offset int64, whence int) (int64, error) {
	var target int64
	switch whence {
	case io.SeekStart:
		target = offset
	case io.SeekCurrent:
		target = r.pos + offset
	case io.SeekEnd:
		target = r.layout.RealSize + offset
	default:
		return 0, fmt.Errorf("tarx: invalid seek whence %d", whence)
	}
	if target < 0 {
		return 0, fmt.Errorf("tarx: negative sparse seek position %d", target)
	}
	r.pos = target
	return target, nil
}

// sparseStreamReader reconstructs a sparse file from a sequential archive
// stream positioned immediately after the parsed map blocks.
type sparseStreamReader struct {
	r      io.Reader
	layout *SparseLayout
	pos    int64
}

func newSparseStreamReader(r io.Reader, layout *SparseLayout) *sparseStreamReader {
	return &sparseStreamReader{r: r, layout: layout}
}

func (r *sparseStreamReader) Read(p []byte) (int, error) {
	if r.pos >= r.layout.RealSize {
		return 0, io.EOF
	}
	interval := r.layout.intervalAt(r.pos)
	chunkLength := minInt64(int64(len(p)), interval.end-r.pos)
	if chunkLength <= 0 {
		return 0, fmt.Errorf("%w: empty stream interval at %d", ErrSparseLayout, r.pos)
	}
	if !interval.data {
		for i := 0; i < int(chunkLength); i++ {
			p[i] = 0
		}
		r.pos += chunkLength
		return int(chunkLength), nil
	}
	n, err := io.ReadFull(r.r, p[:chunkLength])
	r.pos += int64(n)
	if err != nil {
		return n, fmt.Errorf("%w: reading stored sparse segment: %v", ErrTruncated, err)
	}
	return n, nil
}

// ParseSparseMap decodes a complete textual map, optionally followed by NUL
// block padding.
func ParseSparseMap(data []byte, realSize int64) (*SparseLayout, error) {
	text := bytes.TrimRight(data, "\x00")
	tokens := strings.Fields(string(text))
	if len(tokens) == 0 {
		return nil, fmt.Errorf("%w: empty map", ErrSparseLayout)
	}
	count, err := strconv.ParseInt(tokens[0], 10, 64)
	if err != nil || count <= 0 || count > int64(len(tokens)) {
		return nil, fmt.Errorf("%w: invalid entry count %q", ErrSparseLayout, tokens[0])
	}
	expected := 1 + 2*count
	if int64(len(tokens)) != expected {
		return nil, fmt.Errorf("%w: expected %d map numbers, got %d", ErrSparseLayout, expected, len(tokens))
	}
	pairs := make([]Segment, 0, count)
	for i := int64(1); i < expected; i += 2 {
		offset, err := strconv.ParseInt(tokens[i], 10, 64)
		if err != nil {
			return nil, fmt.Errorf("%w: invalid offset %q", ErrSparseLayout, tokens[i])
		}
		length, err := strconv.ParseInt(tokens[i+1], 10, 64)
		if err != nil {
			return nil, fmt.Errorf("%w: invalid length %q", ErrSparseLayout, tokens[i+1])
		}
		pairs = append(pairs, Segment{Offset: offset, Length: length})
	}
	return BuildSparseLayout(realSize, pairs)
}

// readSparseMapBlocks reads map blocks until the framed decimal map is
// complete, then validates the map against the physical member payload size.
func readSparseMapBlocks(r io.Reader, containerSize, realSize int64) (*SparseLayout, int, error) {
	var accumulated []byte
	blocks := 0
	for {
		block := make([]byte, BlockSize)
		if _, err := io.ReadFull(r, block); err != nil {
			return nil, 0, fmt.Errorf("%w: reading sparse map: %v", ErrTruncated, err)
		}
		blocks++
		accumulated = append(accumulated, block...)

		if layout, ok, err := tryParseCompleteMap(accumulated, realSize); err != nil {
			return nil, 0, err
		} else if ok {
			layout.MapBlocks = blocks
			stored, err := layout.StoredBytes()
			if err != nil {
				return nil, 0, err
			}
			expectedContainer := int64(blocks*BlockSize) + stored
			if expectedContainer != containerSize {
				return nil, 0, fmt.Errorf("%w: map/data size %d does not match USTAR size %d",
					ErrSparseLayout, expectedContainer, containerSize)
			}
			return layout, blocks, nil
		}

		if int64(blocks*BlockSize) >= containerSize {
			return nil, 0, fmt.Errorf("%w: incomplete map within %d-byte payload", ErrSparseLayout, containerSize)
		}
	}
}

func tryParseCompleteMap(data []byte, realSize int64) (*SparseLayout, bool, error) {
	var complete bytes.Buffer
	for _, line := range bytes.SplitAfter(data, []byte{'\n'}) {
		if len(line) > 0 && line[len(line)-1] == '\n' {
			complete.Write(line)
		}
	}
	if complete.Len() == 0 {
		return nil, false, nil
	}
	tokens := strings.Fields(complete.String())
	if len(tokens) == 0 {
		return nil, false, nil
	}
	count, err := strconv.ParseInt(tokens[0], 10, 64)
	if err != nil || count <= 0 {
		return nil, false, fmt.Errorf("%w: invalid map count %q", ErrSparseLayout, tokens[0])
	}
	expected := int(1 + 2*count)
	if len(tokens) < expected {
		return nil, false, nil
	}
	if len(tokens) != expected {
		return nil, false, fmt.Errorf("%w: map has %d numbers but count declares %d pairs",
			ErrSparseLayout, len(tokens), count)
	}
	layout, err := ParseSparseMap(complete.Bytes(), realSize)
	if err != nil {
		return nil, false, err
	}
	return layout, true, nil
}

// ScanBlockSegments scans a ReaderAt in fixed blocks and coalesces adjacent
// nonzero blocks. It never allocates a full disk image.
func ScanBlockSegments(readerAt io.ReaderAt, size, blockSize int64) ([]Segment, error) {
	if size < 0 {
		return nil, &SparseError{Reason: "negative scan size", Length: size}
	}
	if blockSize <= 0 {
		blockSize = 4096
	}
	buffer := make([]byte, blockSize)
	var segments []Segment
	for offset := int64(0); offset < size; offset += blockSize {
		length := blockSize
		if offset+length > size {
			length = size - offset
		}
		chunk := buffer[:length]
		n, err := readerAt.ReadAt(chunk, offset)
		if err != nil && !errors.Is(err, io.EOF) {
			return nil, fmt.Errorf("tarx: scanning sparse blocks at %d: %w", offset, err)
		}
		if n < len(chunk) {
			return nil, fmt.Errorf("%w: short sparse scan read at %d", ErrTruncated, offset)
		}
		if allZeroBytes(chunk) {
			continue
		}
		if len(segments) > 0 {
			last := &segments[len(segments)-1]
			if last.Offset+last.Length == offset {
				last.Length += length
				continue
			}
		}
		segments = append(segments, Segment{Offset: offset, Length: length})
	}
	if err := ValidateSparseSegments(size, segments); err != nil {
		return nil, err
	}
	return segments, nil
}

func allZeroBytes(p []byte) bool {
	for _, b := range p {
		if b != 0 {
			return false
		}
	}
	return true
}

func minInt64(a, b int64) int64 {
	if a < b {
		return a
	}
	return b
}
