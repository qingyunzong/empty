// Package wal implements the durable append-only commit log and the
// zero-lock group-commit flush/wake barrier used by the exactly-once engine.
//
// The log uses length-prefixed frames protected by CRC32C. Recovery scans the
// prefix, stops at the first torn/corrupt tail frame and reports the valid
// end offset so the engine can truncate the partial tail before serving.
package wal

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"sync"
)

const (
	// FrameMagic identifies a commit frame.
	FrameMagic = "DCWL"
	// FrameVersion is the only supported frame version.
	FrameVersion uint16 = 1

	// TypeCommit is a normal request commit record.
	TypeCommit uint8 = 1

	frameHeaderSize = 32 // magic4 + version2 + type1 + flags1 + seq8 + ts8 + idLen4 + payloadLen4
	crcSize         = 4

	// DefaultMaxFrameBytes bounds a single decoded frame (id + payload).
	DefaultMaxFrameBytes = 64 << 20
)

var (
	// ErrClosed is returned when the log or barrier has been closed.
	ErrClosed = errors.New("wal: closed")
	// ErrBadMagic means a frame does not start with FrameMagic.
	ErrBadMagic = errors.New("wal: bad frame magic")
	// ErrBadVersion means an unsupported frame version.
	ErrBadVersion = errors.New("wal: unsupported frame version")
	// ErrCRC means a frame failed its CRC checksum.
	ErrCRC = errors.New("wal: frame crc mismatch")
	// ErrTornTail means the log ends with a partial frame.
	ErrTornTail = errors.New("wal: torn frame tail")
	// ErrFrameTooLarge means a frame declares an implausible length.
	ErrFrameTooLarge = errors.New("wal: frame exceeds max size")

	crcTable = crc32.MakeTable(crc32.Castagnoli)

	errCleanEOF = errors.New("wal: clean end of log")
)

// Record is one committed request.
type Record struct {
	Seq     uint64
	Type    uint8
	ID      string
	Payload []byte
	Ts      int64

	// Offset is the frame start in the file (populated on append/replay).
	Offset int64
	// EndOffset is the offset just after the frame.
	EndOffset int64
}

// AppendResult describes one frame written by AppendBatch.
type AppendResult struct {
	Seq       uint64
	Offset    int64
	EndOffset int64
}

// File is the file surface the log needs. *os.File satisfies it; tests may
// wrap it to inject torn writes or faults.
type File interface {
	io.Reader
	io.Writer
	io.Seeker
	io.Closer
	Sync() error
	Truncate(size int64) error
	Stat() (os.FileInfo, error)
}

// Options configures a Log.
type Options struct {
	// Path is the WAL file path when OpenFile is nil.
	Path string
	// OpenFile overrides file creation/open (fault injection in tests).
	OpenFile func(path string) (File, error)
	// MaxFrameBytes limits decoded frame body size.
	MaxFrameBytes int
}

// Log is a concurrency-safe framed append-only WAL. The group committer is
// the only normal writer; the mutex additionally protects lifecycle and
// recovery truncation.
type Log struct {
	mu       sync.Mutex
	f        File
	path     string
	size     int64
	nextSeq  uint64
	maxFrame int
	closed   bool
}

// Open opens (or creates) the WAL at opts.Path. No replay is performed here;
// callers use ReplayFrom/Replay to rebuild state.
func Open(opts Options) (*Log, error) {
	maxFrame := opts.MaxFrameBytes
	if maxFrame <= 0 {
		maxFrame = DefaultMaxFrameBytes
	}
	opener := opts.OpenFile
	if opener == nil {
		opener = func(path string) (File, error) {
			return os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o644)
		}
	}
	f, err := opener(opts.Path)
	if err != nil {
		return nil, err
	}
	info, err := f.Stat()
	if err != nil {
		_ = f.Close()
		return nil, err
	}
	return &Log{
		f:        f,
		path:     opts.Path,
		size:     info.Size(),
		maxFrame: maxFrame,
	}, nil
}

// Path returns the WAL path.
func (l *Log) Path() string { return l.path }

// Size returns the current known file size.
func (l *Log) Size() int64 {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.size
}

// SetNextSeq sets the sequence counter used for records with Seq == 0. It is
// called after replay with the highest sequence found in the log/snapshot.
func (l *Log) SetNextSeq(seq uint64) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if seq > l.nextSeq {
		l.nextSeq = seq
	}
}

// AppendBatch encodes all records as consecutive frames, writes them with a
// single Write and performs one fsync for the whole batch. Each record with
// Seq == 0 receives the next sequence number.
func (l *Log) AppendBatch(recs []Record) ([]AppendResult, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return nil, ErrClosed
	}
	if len(recs) == 0 {
		return nil, nil
	}

	var buf []byte
	results := make([]AppendResult, len(recs))
	base := l.size
	for i := range recs {
		rec := recs[i]
		if rec.Type == 0 {
			rec.Type = TypeCommit
		}
		if rec.Seq == 0 {
			l.nextSeq++
			rec.Seq = l.nextSeq
		} else if rec.Seq > l.nextSeq {
			l.nextSeq = rec.Seq
		}
		frame, err := EncodeFrame(&rec)
		if err != nil {
			return nil, err
		}
		offset := base + int64(len(buf))
		buf = append(buf, frame...)
		results[i] = AppendResult{
			Seq:       rec.Seq,
			Offset:    offset,
			EndOffset: offset + int64(len(frame)),
		}
	}
	n, err := writeFull(l.f, buf)
	if err != nil {
		return results, fmt.Errorf("wal append: %w", err)
	}
	l.size += int64(n)
	if err := l.f.Sync(); err != nil {
		return results, fmt.Errorf("wal sync: %w", err)
	}
	return results, nil
}

// Sync fsyncs the log file.
func (l *Log) Sync() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return ErrClosed
	}
	return l.f.Sync()
}

// Truncate discards all bytes beyond size and fsyncs.
func (l *Log) Truncate(size int64) error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return ErrClosed
	}
	if size < 0 || size > l.size {
		return fmt.Errorf("wal: invalid truncate size %d (size %d)", size, l.size)
	}
	if err := l.f.Truncate(size); err != nil {
		return err
	}
	l.size = size
	return l.f.Sync()
}

// Close closes the underlying file.
func (l *Log) Close() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return nil
	}
	l.closed = true
	return l.f.Close()
}

// ReplayResult is the outcome of a scan.
type ReplayResult struct {
	// Records are the valid frames decoded from [From, ValidEnd).
	Records []Record
	// ValidEnd is the offset of the first undecodable frame (or EOF).
	ValidEnd int64
	// Size is the file size observed before scanning.
	Size int64
	// Torn is true when scanning stopped at a partial/corrupt tail frame.
	Torn bool
}

// Replay scans the whole log from offset zero.
func (l *Log) Replay() (ReplayResult, error) { return l.ReplayFrom(0) }

// ReplayFrom scans frames starting at offset from (typically a snapshot's
// EndOffset). A torn or corrupt tail is reported via ReplayResult.Torn
// rather than returned as a Go error so recovery can truncate it.
func (l *Log) ReplayFrom(from int64) (ReplayResult, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return ReplayResult{}, ErrClosed
	}
	info, err := l.f.Stat()
	if err != nil {
		return ReplayResult{}, err
	}
	size := info.Size()
	l.size = size
	if from > size {
		return ReplayResult{ValidEnd: size, Size: size}, nil
	}
	if _, err := l.f.Seek(from, io.SeekStart); err != nil {
		return ReplayResult{}, err
	}

	res := ReplayResult{Size: size, ValidEnd: from}
	pos := from
	maxSeq := l.nextSeq
	for pos < size {
		rec, end, err := decodeFrame(l.f, pos, l.maxFrame)
		if err != nil {
			res.Torn = true
			res.ValidEnd = pos
			l.nextSeq = maxSeq
			return res, nil
		}
		res.Records = append(res.Records, *rec)
		if rec.Seq > maxSeq {
			maxSeq = rec.Seq
		}
		pos = end
		res.ValidEnd = pos
	}
	l.nextSeq = maxSeq
	return res, nil
}

// ScanFile opens path read-only and decodes every valid frame. It is an
// independent verification helper used by tests and CLI tools.
func ScanFile(path string) ([]Record, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return nil, err
	}
	var records []Record
	pos := int64(0)
	for pos < info.Size() {
		rec, end, err := decodeFrame(f, pos, DefaultMaxFrameBytes)
		if err != nil {
			if errors.Is(err, errCleanEOF) {
				break
			}
			return records, fmt.Errorf("scan at offset %d: %w", pos, err)
		}
		records = append(records, *rec)
		pos = end
	}
	return records, nil
}

// EncodeFrame serializes a record into one wire frame (header + body + CRC).
func EncodeFrame(rec *Record) ([]byte, error) {
	if rec == nil {
		return nil, errors.New("wal: nil record")
	}
	idLen := len(rec.ID)
	payloadLen := len(rec.Payload)
	if uint64(idLen)+uint64(payloadLen) > uint64(DefaultMaxFrameBytes) {
		return nil, ErrFrameTooLarge
	}
	typ := rec.Type
	if typ == 0 {
		typ = TypeCommit
	}
	buf := make([]byte, 0, frameHeaderSize+idLen+payloadLen+crcSize)
	buf = append(buf, FrameMagic...)
	buf = appendU16(buf, FrameVersion)
	buf = append(buf, typ, 0x00) // type, flags
	buf = appendU64(buf, rec.Seq)
	buf = appendU64(buf, uint64(rec.Ts))
	buf = appendU32(buf, uint32(idLen))
	buf = appendU32(buf, uint32(payloadLen))
	buf = append(buf, rec.ID...)
	buf = append(buf, rec.Payload...)
	crc := crc32.Checksum(buf, crcTable)
	buf = appendU32(buf, crc)
	return buf, nil
}

// decodeFrame reads one frame from r whose current position must equal pos.
func decodeFrame(r io.Reader, pos int64, maxBody int) (*Record, int64, error) {
	header := make([]byte, frameHeaderSize)
	n, err := io.ReadFull(r, header)
	if err == io.EOF && n == 0 {
		return nil, pos, errCleanEOF
	}
	if err != nil {
		// ErrUnexpectedEOF (partial header) or any read error at a frame
		// boundary is treated as a torn tail.
		return nil, pos, ErrTornTail
	}
	if string(header[0:4]) != FrameMagic {
		return nil, pos, ErrBadMagic
	}
	version := binary.LittleEndian.Uint16(header[4:6])
	if version != FrameVersion {
		return nil, pos, ErrBadVersion
	}
	typ := header[6]
	seq := binary.LittleEndian.Uint64(header[8:16])
	ts := int64(binary.LittleEndian.Uint64(header[16:24]))
	idLen := int(binary.LittleEndian.Uint32(header[24:28]))
	payloadLen := int(binary.LittleEndian.Uint32(header[28:32]))
	if idLen < 0 || payloadLen < 0 || idLen+payloadLen > maxBody {
		return nil, pos, ErrFrameTooLarge
	}
	body := make([]byte, idLen+payloadLen)
	if _, err := io.ReadFull(r, body); err != nil {
		return nil, pos, ErrTornTail
	}
	crcBytes := make([]byte, crcSize)
	if _, err := io.ReadFull(r, crcBytes); err != nil {
		return nil, pos, ErrTornTail
	}
	wantCRC := binary.LittleEndian.Uint32(crcBytes)
	hasher := crc32.New(crcTable)
	_, _ = hasher.Write(header)
	_, _ = hasher.Write(body)
	if hasher.Sum32() != wantCRC {
		return nil, pos, ErrCRC
	}
	rec := &Record{
		Seq:     seq,
		Type:    typ,
		ID:      string(body[:idLen]),
		Payload: append([]byte(nil), body[idLen:]...),
		Ts:      ts,
		Offset:  pos,
	}
	rec.EndOffset = pos + frameHeaderSize + int64(len(body)) + crcSize
	return rec, rec.EndOffset, nil
}

func writeFull(w io.Writer, p []byte) (int, error) {
	total := 0
	for len(p) > 0 {
		n, err := w.Write(p)
		total += n
		if err != nil {
			return total, err
		}
		if n <= 0 {
			return total, io.ErrShortWrite
		}
		p = p[n:]
	}
	return total, nil
}

func appendU16(b []byte, v uint16) []byte {
	var buf [2]byte
	binary.LittleEndian.PutUint16(buf[:], v)
	return append(b, buf[:]...)
}

func appendU32(b []byte, v uint32) []byte {
	var buf [4]byte
	binary.LittleEndian.PutUint32(buf[:], v)
	return append(b, buf[:]...)
}

func appendU64(b []byte, v uint64) []byte {
	var buf [8]byte
	binary.LittleEndian.PutUint64(buf[:], v)
	return append(b, buf[:]...)
}
