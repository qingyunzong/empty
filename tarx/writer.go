package tarx

import (
	"fmt"
	"io"
	"time"
)

// Writer writes POSIX USTAR/PAX tar archives with optional PAX Sparse 1.0
// members. It is safe for sequential use by one goroutine.
type Writer struct {
	w          io.Writer
	global     map[string]string
	paxCount   int
	entryCount int
	closed     bool
}

// NewWriter wraps w with a tar stream writer.
func NewWriter(w io.Writer) *Writer {
	return &Writer{w: w, global: map[string]string{}}
}

// GlobalPAX returns the records written by WriteGlobalPAX and retained by this
// writer for documentation. The archive reader independently inherits the
// physical global PAX header.
func (w *Writer) GlobalPAX() map[string]string {
	return cloneStringMap(w.global)
}

// WriteGlobalPAX writes a typeflag 'g' PAX header. Records apply to every
// subsequent entry until another global header replaces/updates keys.
func (w *Writer) WriteGlobalPAX(records map[string]string) error {
	if w.closed {
		return ErrClosedWriter
	}
	if err := w.writePAXHeader(TypePAXGlobal, records, "global"); err != nil {
		return err
	}
	if w.global == nil {
		w.global = map[string]string{}
	}
	for key, value := range records {
		w.global[key] = value
	}
	return nil
}

// WriteEntry writes one ordinary member and copies exactly h.Size bytes from
// r. A nil reader is valid for zero-length members such as directories.
// Long paths/links, nanosecond times, large numeric fields and xattrs are
// emitted as local PAX records when required.
func (w *Writer) WriteEntry(h Header, r io.Reader) error {
	if w.closed {
		return ErrClosedWriter
	}
	normalizeHeader(&h)
	records := paxRecordsForHeader(&h)
	if len(records) > 0 {
		if err := w.writePAXHeader(TypePAXExtended, records, "entry"); err != nil {
			return err
		}
	}
	block, err := encodeUSTARBlock(&h, h.Size)
	if err != nil {
		return err
	}
	if err := writeFull(w.w, block); err != nil {
		return err
	}
	if h.Size > 0 {
		if r == nil {
			return fmt.Errorf("tarx: entry %q has size %d but no reader", h.Name, h.Size)
		}
		if _, err := io.CopyN(w.w, r, h.Size); err != nil {
			return fmt.Errorf("tarx: writing data for %q: %w", h.Name, err)
		}
	}
	if err := writeZeroPadding(w.w, h.Size); err != nil {
		return err
	}
	w.entryCount++
	return nil
}

// WriteSparseEntry writes a PAX Sparse 1.0 image. ra provides logical file
// bytes. If Header.Sparse.Segments is nil, nonzero 4 KiB blocks are scanned
// and adjacent nonzero blocks are coalesced. Explicit segments are validated
// and stored in map order.
func (w *Writer) WriteSparseEntry(h Header, ra io.ReaderAt) error {
	if w.closed {
		return ErrClosedWriter
	}
	if ra == nil {
		return fmt.Errorf("tarx: sparse entry %q requires an io.ReaderAt", h.Name)
	}
	normalizeHeader(&h)

	realSize := h.Size
	blockSize := int64(4096)
	var segments []Segment
	major, minor := 1, 0
	if h.Sparse != nil {
		if h.Sparse.RealSize > 0 {
			realSize = h.Sparse.RealSize
		}
		segments = h.Sparse.Segments
		if h.Sparse.ScanBlockSize > 0 {
			blockSize = h.Sparse.ScanBlockSize
		}
		if h.Sparse.Major != 0 {
			major = h.Sparse.Major
		}
		minor = h.Sparse.Minor
	}
	if realSize < 0 {
		return &SparseError{Reason: "negative real size", Length: realSize}
	}
	if major != 1 || minor != 0 {
		return fmt.Errorf("%w: only GNU.sparse 1.0 is supported", ErrSparseLayout)
	}
	if segments == nil {
		scanned, err := ScanBlockSegments(ra, realSize, blockSize)
		if err != nil {
			return err
		}
		segments = scanned
	} else if err := ValidateSparseSegments(realSize, segments); err != nil {
		return err
	}

	mapBytes, err := EncodeSparseMap(segments, realSize)
	if err != nil {
		return err
	}
	mapRegionSize := alignBlock(int64(len(mapBytes)))
	storedBytes, err := sumSegmentLengths(segments)
	if err != nil {
		return err
	}
	containerSize := mapRegionSize + storedBytes

	records := paxRecordsForHeaderOptions(&h, false)
	records["GNU.sparse.major"] = fmt.Sprintf("%d", major)
	records["GNU.sparse.minor"] = fmt.Sprintf("%d", minor)
	records["GNU.sparse.name"] = h.Name
	records["GNU.sparse.realsize"] = fmt.Sprintf("%d", realSize)
	if err := w.writePAXHeader(TypePAXExtended, records, "sparse"); err != nil {
		return err
	}

	target := h
	target.Typeflag = TypeRegular
	target.Size = containerSize
	block, err := encodeUSTARBlock(&target, containerSize)
	if err != nil {
		return err
	}
	if err := writeFull(w.w, block); err != nil {
		return err
	}
	mapBlock := make([]byte, mapRegionSize)
	copy(mapBlock, mapBytes)
	if err := writeFull(w.w, mapBlock); err != nil {
		return err
	}
	for _, segment := range segments {
		section := io.NewSectionReader(ra, segment.Offset, segment.Length)
		if _, err := io.CopyN(w.w, section, segment.Length); err != nil {
			return fmt.Errorf("tarx: writing sparse segment at %d: %w", segment.Offset, err)
		}
	}
	if err := writeZeroPadding(w.w, containerSize); err != nil {
		return err
	}
	w.entryCount++
	return nil
}

// Close writes the two required all-zero 512-byte EOF blocks.
func (w *Writer) Close() error {
	if w.closed {
		return nil
	}
	if err := writeFull(w.w, make([]byte, 2*BlockSize)); err != nil {
		return err
	}
	w.closed = true
	return nil
}

func (w *Writer) writePAXHeader(flag TypeFlag, records map[string]string, label string) error {
	data, err := EncodePAXMap(records)
	if err != nil {
		return err
	}
	header := &Header{
		Name:     fmt.Sprintf("PaxHeaders/%s-%06d", label, w.paxCount),
		Mode:     0o644,
		ModTime:  time.Now().UTC(),
		Typeflag: flag,
	}
	w.paxCount++
	block, err := encodeUSTARBlock(header, int64(len(data)))
	if err != nil {
		return err
	}
	if err := writeFull(w.w, block); err != nil {
		return err
	}
	if err := writeFull(w.w, data); err != nil {
		return err
	}
	return writeZeroPadding(w.w, int64(len(data)))
}

func normalizeHeader(h *Header) {
	if h.Typeflag == 0 {
		h.Typeflag = TypeRegular
	}
	if h.Mode == 0 {
		if h.Typeflag == TypeDirectory {
			h.Mode = 0o755
		} else {
			h.Mode = 0o644
		}
	}
}

func sumSegmentLengths(segments []Segment) (int64, error) {
	var total int64
	for _, segment := range segments {
		if total > (1<<63-1)-segment.Length {
			return 0, &SparseError{Reason: "stored length overflows int64"}
		}
		total += segment.Length
	}
	return total, nil
}
