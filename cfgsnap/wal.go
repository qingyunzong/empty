package cfgsnap

import (
	"bufio"
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

const (
	walDirName   = "wal"
	lockFileName = "store.lock"
	walBufSize   = 64 << 10
	segPrefix    = "segment-"
	segDigits    = 20
)

// walSegmentBytes is a variable so tests can shrink the rotation budget to
// force a batch across segment boundaries.
var walSegmentBytes int64 = 64 << 20

// walWriter appends framed records across fixed-size, numbered segments.
// A segment is never reopened for writing once closed; rotation always moves
// to a fresh file so that sealed segments stay immutable.
type walWriter struct {
	dir       string
	file      *os.File
	buf       *bufio.Writer
	nextIndex int
	segmentNo int
	written   int
	sync      bool
}

func openWALWriter(dir string, sync bool, startIndex int) (*walWriter, error) {
	w := &walWriter{
		dir:       filepath.Join(dir, walDirName),
		nextIndex: startIndex,
		sync:      sync,
	}
	if err := os.MkdirAll(w.dir, 0o755); err != nil {
		return nil, err
	}
	if err := w.rotate(); err != nil {
		return nil, err
	}
	return w, nil
}

func segmentName(index int) string {
	return fmt.Sprintf("%s%0*d.wal", segPrefix, segDigits, index)
}

func segmentIndex(name string) (int, bool) {
	if !strings.HasPrefix(name, segPrefix) || !strings.HasSuffix(name, ".wal") {
		return 0, false
	}
	var idx int
	for _, c := range name[len(segPrefix) : len(name)-len(".wal")] {
		if c < '0' || c > '9' {
			return 0, false
		}
		idx = idx*10 + int(c-'0')
	}
	return idx, true
}

func (w *walWriter) rotate() error {
	if w.file != nil {
		if err := w.buf.Flush(); err != nil {
			return err
		}
		if w.sync {
			if err := w.file.Sync(); err != nil {
				return err
			}
		}
		if err := w.file.Close(); err != nil {
			return err
		}
	}

	path := filepath.Join(w.dir, segmentName(w.nextIndex))
	f, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY|os.O_EXCL, 0o644)
	if err != nil {
		return err
	}
	w.file = f
	w.buf = bufio.NewWriterSize(f, walBufSize)
	w.segmentNo = w.nextIndex
	w.nextIndex++
	w.written = 0
	return syncDir(w.dir)
}

// append writes one framed record, rotating segments first when the current
// segment is already at or over its size budget.
func (w *walWriter) append(recType byte, payload []byte) error {
	frame := encodeFrame(recType, payload)
	if len(frame) > frameMaxSize {
		return errFrameTooLarge
	}
	if w.written > 0 && int64(w.written+len(frame)) > walSegmentBytes {
		if err := w.rotate(); err != nil {
			return err
		}
	}
	if _, err := w.buf.Write(frame); err != nil {
		return err
	}
	w.written += len(frame)
	return nil
}

// commitPoint flushes buffered bytes to the kernel and, when durability is
// enabled, fsyncs them so every record written before this call survives a
// power loss or SIGKILL.
func (w *walWriter) commitPoint() error {
	if err := w.buf.Flush(); err != nil {
		return err
	}
	if w.sync {
		return w.file.Sync()
	}
	return nil
}

func (w *walWriter) close() error {
	if w.file == nil {
		return nil
	}
	if err := w.buf.Flush(); err != nil {
		return err
	}
	var err error
	if w.sync {
		err = w.file.Sync()
	}
	if cerr := w.file.Close(); err == nil {
		err = cerr
	}
	w.file = nil
	return err
}

// walRecord is one decoded frame read back during recovery.
type walRecord struct {
	recType byte
	payload []byte
}

// readSegments returns every segment path in numeric order.
func readSegments(dir string) ([]string, error) {
	entries, err := os.ReadDir(filepath.Join(dir, walDirName))
	if err != nil {
		return nil, err
	}
	type seg struct {
		index int
		path  string
	}
	var segs []seg
	for _, ent := range entries {
		if ent.IsDir() {
			continue
		}
		idx, ok := segmentIndex(ent.Name())
		if !ok {
			continue
		}
		segs = append(segs, seg{idx, filepath.Join(dir, walDirName, ent.Name())})
	}
	sort.Slice(segs, func(i, j int) bool { return segs[i].index < segs[j].index })
	paths := make([]string, len(segs))
	for i, s := range segs {
		paths[i] = s.path
	}
	return paths, nil
}

// readSegment streams framed records from one segment. It returns the byte
// offset immediately after the last valid frame; bytes from that offset to
// EOF form the torn tail and are ignored (and truncated away by the caller
// for the final segment).
func readSegment(path string) (recs []walRecord, cleanOffset int64, err error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, 0, err
	}
	defer f.Close()

	var off int64
	hdr := make([]byte, frameHdrSize)
	for {
		n, readErr := io.ReadFull(f, hdr)
		if readErr == io.EOF && n == 0 {
			return recs, off, nil
		}
		if readErr == io.ErrUnexpectedEOF || readErr == io.EOF {
			return recs, off, errTornTail
		}
		if readErr != nil {
			return nil, 0, readErr
		}
		frameLen := int(binary.BigEndian.Uint32(hdr[0:4]))
		if frameLen < frameHdrSize+1 || frameLen > frameMaxSize {
			return nil, 0, fmt.Errorf("%w: bad frame length %d", errCorruptRecord, frameLen)
		}
		body := make([]byte, frameLen-frameHdrSize)
		n, readErr = io.ReadFull(f, body)
		if readErr == io.ErrUnexpectedEOF || readErr == io.EOF {
			return recs, off, errTornTail
		}
		if readErr != nil {
			return nil, 0, readErr
		}
		wantCRC := binary.BigEndian.Uint32(hdr[4:8])
		if crc32.Checksum(body, crcTable) != wantCRC {
			return nil, 0, errCorruptRecord
		}
		recs = append(recs, walRecord{recType: body[0], payload: body[1:]})
		off += int64(frameLen)
	}
}

// truncateTail drops any bytes beyond cleanOffset in the final segment and
// fsyncs both the file and its directory so the truncation is durable.
func truncateTail(path string, cleanOffset int64) error {
	f, err := os.OpenFile(path, os.O_RDWR, 0o644)
	if err != nil {
		return err
	}
	info, err := f.Stat()
	if err != nil {
		f.Close()
		return err
	}
	if info.Size() == cleanOffset {
		f.Close()
		return nil
	}
	if err := f.Truncate(cleanOffset); err != nil {
		f.Close()
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}
	return syncDir(filepath.Dir(path))
}

func syncDir(path string) error {
	d, err := os.Open(path)
	if err != nil {
		return err
	}
	err = d.Sync()
	if cerr := d.Close(); err == nil {
		err = cerr
	}
	return err
}

// errTornTail marks an incomplete final frame; it is only legal at the very
// end of the final segment because later sealed segments exist past it.
var errTornTail = errors.New("cfgsnap: torn wal tail")
