package tarx

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"strconv"
	"time"
)

const maxPAXPayload = 64 << 20
const maxGNUNamePayload = 16 << 20

type countingReader struct {
	r io.Reader
	n int64
}

func (c *countingReader) Read(p []byte) (int, error) {
	n, err := c.r.Read(p)
	c.n += int64(n)
	return n, err
}

// Reader streams a tar archive without using archive/tar.
type Reader struct {
	src io.Reader
	at  io.ReaderAt
	cr  *countingReader

	global       map[string]string
	pendingLocal map[string]string
	pendingGNU   string
	active       *Entry
}

// NewReader creates a streaming tar reader. If r also implements io.ReaderAt
// (for example *os.File or *bytes.Reader), sparse entries can additionally be
// opened with Entry.SparseReaderAt for logical-offset random reads.
func NewReader(r io.Reader) *Reader {
	cr := &countingReader{r: r}
	reader := &Reader{
		src:    cr,
		cr:     cr,
		global: map[string]string{},
	}
	if at, ok := r.(io.ReaderAt); ok {
		reader.at = at
	}
	return reader
}

// Entry is one decoded tar member.
type Entry struct {
	Header       *Header
	PhysicalSize int64
	DataStart    int64
	LocalPAX     map[string]string
	GlobalPAX    map[string]string
	Sparse       *SparseLayout

	r *Reader
}

// Next advances to the next non-PAX member. PAX x/g and GNU long-name blocks
// are consumed internally. It returns io.EOF after recognizing the two zero
// 512-byte EOF blocks.
func (r *Reader) Next() (*Entry, error) {
	if err := r.skipActive(); err != nil {
		return nil, err
	}
	for {
		block, err := readBlock(r.cr)
		if errors.Is(err, io.EOF) {
			return nil, io.EOF
		}
		if err != nil {
			return nil, err
		}
		if isZeroBlock(block) {
			if err := r.readSecondEOFBlock(); err != nil {
				return nil, err
			}
			return nil, io.EOF
		}
		raw, err := parseHeaderBlock(block)
		if err != nil {
			return nil, err
		}

		switch raw.Typeflag {
		case TypePAXExtended:
			data, err := r.readPayload(raw.Size, maxPAXPayload)
			if err != nil {
				return nil, err
			}
			records, err := DecodePAX(data)
			if err != nil {
				return nil, err
			}
			r.pendingLocal = records
			continue

		case TypePAXGlobal:
			data, err := r.readPayload(raw.Size, maxPAXPayload)
			if err != nil {
				return nil, err
			}
			records, err := DecodePAX(data)
			if err != nil {
				return nil, err
			}
			if r.global == nil {
				r.global = map[string]string{}
			}
			for key, value := range records {
				r.global[key] = value
			}
			continue

		case TypeGNULongName, TypeGNULongLink:
			data, err := r.readPayload(raw.Size, maxGNUNamePayload)
			if err != nil {
				return nil, err
			}
			r.pendingGNU = string(bytesTrimNull(data))
			continue

		default:
			return r.buildEntry(raw)
		}
	}
}

func (r *Reader) readSecondEOFBlock() error {
	second, err := readBlock(r.cr)
	if errors.Is(err, io.EOF) {
		return fmt.Errorf("%w: missing second zero EOF block", ErrTruncated)
	}
	if err != nil {
		return err
	}
	if !isZeroBlock(second) {
		return fmt.Errorf("%w: second EOF block is not all zero", ErrInvalidHeader)
	}
	return nil
}

func (r *Reader) readPayload(size, maxSize int64) ([]byte, error) {
	if size < 0 || size > maxSize {
		return nil, fmt.Errorf("%w: PAX/GNU payload size %d exceeds limit %d", ErrInvalidHeader, size, maxSize)
	}
	data := make([]byte, size)
	if _, err := io.ReadFull(r.cr, data); err != nil {
		return nil, fmt.Errorf("%w: payload at current block: %v", ErrTruncated, err)
	}
	if padding := alignBlock(size) - size; padding > 0 {
		if _, err := io.CopyN(io.Discard, r.cr, padding); err != nil {
			return nil, fmt.Errorf("%w: payload padding: %v", ErrTruncated, err)
		}
	}
	return data, nil
}

func (r *Reader) skipActive() error {
	entry := r.active
	if entry == nil {
		return nil
	}
	target := entry.DataStart + alignBlock(entry.PhysicalSize)
	if r.cr.n < target {
		if _, err := io.CopyN(io.Discard, r.cr, target-r.cr.n); err != nil {
			return fmt.Errorf("%w: skipping previous entry: %v", ErrTruncated, err)
		}
	} else if r.cr.n > target {
		return fmt.Errorf("%w: reader consumed past entry boundary", ErrInvalidHeader)
	}
	r.active = nil
	return nil
}

func mergePAXMaps(global, local map[string]string) map[string]string {
	merged := make(map[string]string, len(global)+len(local))
	for key, value := range global {
		merged[key] = value
	}
	for key, value := range local {
		merged[key] = value
	}
	return merged
}

func (r *Reader) buildEntry(raw *rawHeader) (*Entry, error) {
	header := &Header{
		Name:      raw.Name,
		LinkName:  raw.LinkName,
		Mode:      raw.Mode,
		UID:       int(raw.UID),
		GID:       int(raw.GID),
		UserName:  raw.Uname,
		GroupName: raw.Gname,
		Size:      raw.Size,
		ModTime:   time.Unix(raw.ModTime, 0).UTC(),
		Typeflag:  raw.Typeflag,
		DevMajor:  raw.DevMajor,
		DevMinor:  raw.DevMinor,
		Xattrs:    map[string]string{},
		PAX:       map[string]string{},
	}
	if r.pendingGNU != "" {
		header.Name = r.pendingGNU
	}
	if err := applyPAXRecords(header, r.global); err != nil {
		return nil, err
	}
	local := r.pendingLocal
	if local != nil {
		if err := applyPAXRecords(header, local); err != nil {
			return nil, err
		}
	}
	effective := mergePAXMaps(r.global, local)

	entry := &Entry{
		Header:       header,
		PhysicalSize: raw.Size,
		DataStart:    r.cr.n,
		LocalPAX:     cloneStringMap(local),
		GlobalPAX:    cloneStringMap(r.global),
		r:            r,
	}

	if major, minor, realSize, ok := sparsePAX(effective); ok {
		layout, _, err := readSparseMapBlocks(r.cr, raw.Size, realSize)
		if err != nil {
			return nil, err
		}
		entry.Sparse = layout
		header.Sparse = &SparseInfo{Major: major, Minor: minor, RealSize: realSize}
		header.Size = realSize
		if name := effective["GNU.sparse.name"]; name != "" {
			header.Name = name
		}
	} else if local != nil {
		if _, overridden := local["size"]; overridden {
			entry.PhysicalSize = header.Size
		}
	}

	r.pendingLocal = nil
	r.pendingGNU = ""
	r.active = entry
	return entry, nil
}

func sparsePAX(records map[string]string) (major, minor int, realSize int64, ok bool) {
	if records["GNU.sparse.major"] != "1" || records["GNU.sparse.minor"] != "0" {
		return 0, 0, 0, false
	}
	value, err := strconv.ParseInt(records["GNU.sparse.realsize"], 10, 64)
	if err != nil || value < 0 {
		return 0, 0, 0, false
	}
	return 1, 0, value, true
}

// Open returns the member content as a stream. For sparse entries it emits
// the reconstructed logical image, including zero holes. Random access is
// available through SparseReaderAt when the archive source is ReaderAt.
func (e *Entry) Open() (io.ReadCloser, error) {
	if e.Sparse != nil {
		return io.NopCloser(newSparseStreamReader(e.r.cr, e.Sparse)), nil
	}
	if e.Header.Size < 0 {
		return nil, fmt.Errorf("%w: negative entry size", ErrInvalidHeader)
	}
	return io.NopCloser(io.LimitReader(e.r.cr, e.Header.Size)), nil
}

// SparseReaderAt returns a random-access reconstructor for a sparse entry.
func (e *Entry) SparseReaderAt() (*SparseReader, error) {
	if e.Sparse == nil {
		return nil, ErrNotSparse
	}
	if e.r.at == nil {
		return nil, ErrRandomAccess
	}
	payload := io.NewSectionReader(e.r.at, e.DataStart, e.PhysicalSize)
	return NewSparseReader(payload, e.Sparse), nil
}

func bytesTrimNull(data []byte) []byte {
	return bytes.TrimRight(data, "\x00")
}
