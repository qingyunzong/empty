// Package wal implements a durable, append-only write-ahead log used by the
// two-phase commit coordinator.
//
// Each record is stored as a length-framed binary frame followed by a CRC32
// checksum. Every append is written fully and fsynced before Append returns,
// so a record is durable at the commit point. Replay is tolerant of a torn
// trailing frame (a crash mid-append): the incomplete tail is ignored and all
// complete, checksum-valid records are returned in order.
package wal

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"sync"
)

// Kind is the WAL record kind.
type Kind uint8

const (
	// KindUnknown is the zero value.
	KindUnknown Kind = 0
	// KindPrepare marks a durable phase-1 branch prepare record.
	KindPrepare Kind = 1
	// KindCommit marks the durable commit decision.
	KindCommit Kind = 2
	// KindAbort marks an abort decision (explicit or recovery sweep).
	KindAbort Kind = 3
)

const (
	frameLenSize = 4
	crcSize      = 4
	// maxFrame bounds a single frame (16 MiB body) to reject garbage lengths.
	maxFrame = 16<<20 + crcSize
	// maxTxnID keeps the 2-byte txn length encoding.
	maxTxnID = 1<<16 - 1
)

// Record is one WAL entry. Payload is opaque to the log; the coordinator
// encodes its branch envelopes there.
type Record struct {
	Kind      Kind
	Seq       uint64
	TxnID     string
	Timestamp int64
	Payload   []byte
}

// Option configures a Log.
type Option func(*Log)

// WithSync controls whether every Append fsyncs the file (default true).
// Disabling sync is only intended for in-process stress tests where durability
// is exercised separately.
func WithSync(enabled bool) Option {
	return func(l *Log) { l.sync = enabled }
}

// WithFilename overrides the default file name "wal.log" inside dir.
func WithFilename(name string) Option {
	return func(l *Log) { l.filename = name }
}

// Log is an append-only framed WAL handle.
type Log struct {
	dir      string
	filename string
	path     string
	f        *os.File
	mu       sync.Mutex
	sync     bool
	seq      uint64
	closed   bool
}

// Open creates (or opens) the WAL file in dir, creating the directory if needed.
func Open(dir string, opts ...Option) (*Log, error) {
	if dir == "" {
		return nil, errors.New("wal: empty directory")
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, fmt.Errorf("wal: create directory %q: %w", dir, err)
	}
	l := &Log{
		dir:      dir,
		filename: "wal.log",
		sync:     true,
	}
	for _, opt := range opts {
		opt(l)
	}
	l.path = filepath.Join(dir, l.filename)

	_, statErr := os.Stat(l.path)
	existed := statErr == nil
	f, err := os.OpenFile(l.path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return nil, fmt.Errorf("wal: open %q: %w", l.path, err)
	}
	l.f = f

	// Persist the directory entry when we created the file so the log itself
	// survives a crash together with its first records.
	if l.sync && !existed {
		if err := syncDir(dir); err != nil {
			_ = f.Close()
			return nil, fmt.Errorf("wal: fsync directory %q: %w", dir, err)
		}
	}
	return l, nil
}

// Path returns the on-disk log file path.
func (l *Log) Path() string { return l.path }

// Append encodes, writes and (when sync is enabled) fsyncs one record. It is
// safe for concurrent use. If Record.Seq is zero the log assigns a monotonic
// sequence number for the lifetime of this handle.
func (l *Log) Append(rec Record) error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed || l.f == nil {
		return errors.New("wal: log is closed")
	}
	if len(rec.TxnID) > maxTxnID {
		return fmt.Errorf("wal: txn id too long (%d > %d)", len(rec.TxnID), maxTxnID)
	}
	if rec.Seq == 0 {
		l.seq++
		rec.Seq = l.seq
	}

	body, err := encodeRecord(&rec)
	if err != nil {
		return err
	}
	crc := crc32.ChecksumIEEE(body)

	frame := make([]byte, 0, frameLenSize+len(body)+crcSize)
	var lengthBuf [4]byte
	binary.BigEndian.PutUint32(lengthBuf[:], uint32(len(body)+crcSize))
	frame = append(frame, lengthBuf[:]...)
	frame = append(frame, body...)
	var crcBuf [4]byte
	binary.BigEndian.PutUint32(crcBuf[:], crc)
	frame = append(frame, crcBuf[:]...)

	if err := writeFull(l.f, frame); err != nil {
		return fmt.Errorf("wal: write record txn=%s: %w", rec.TxnID, err)
	}
	if l.sync {
		if err := l.f.Sync(); err != nil {
			return fmt.Errorf("wal: sync record txn=%s: %w", rec.TxnID, err)
		}
	}
	return nil
}

// Sync forces a file fsync without appending.
func (l *Log) Sync() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.f == nil {
		return errors.New("wal: log is closed")
	}
	return l.f.Sync()
}

// ReadAll replays every complete, checksum-valid record from the log file.
// A torn or corrupt trailing frame stops replay and is ignored (crash tail).
func (l *Log) ReadAll() ([]Record, error) {
	f, err := os.Open(l.path)
	if err != nil {
		return nil, fmt.Errorf("wal: open for replay %q: %w", l.path, err)
	}
	defer f.Close()
	return ReadRecords(f)
}

// Close flushes and closes the underlying file.
func (l *Log) Close() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.closed {
		return nil
	}
	l.closed = true
	if l.f != nil {
		err := l.f.Close()
		l.f = nil
		if err != nil {
			return fmt.Errorf("wal: close %q: %w", l.path, err)
		}
	}
	return nil
}

// ReadRecords decodes frames from r until EOF or a torn/invalid tail.
func ReadRecords(r io.Reader) ([]Record, error) {
	records := make([]Record, 0, 16)
	var lengthBuf [frameLenSize]byte

	for {
		n, err := io.ReadFull(r, lengthBuf[:])
		if err == io.EOF && n == 0 {
			return records, nil
		}
		if err == io.ErrUnexpectedEOF || (err == io.EOF && n > 0) {
			// Partial length header: crash while appending the frame.
			return records, nil
		}
		if err != nil {
			return records, fmt.Errorf("wal: read frame length: %w", err)
		}

		frameLen := binary.BigEndian.Uint32(lengthBuf[:])
		if frameLen < crcSize || frameLen > maxFrame {
			// Garbage or a corrupted length at the tail; stop replay.
			return records, nil
		}
		frame := make([]byte, frameLen)
		if _, err := io.ReadFull(r, frame); err != nil {
			// Partial body/CRC: torn trailing frame.
			return records, nil
		}

		body := frame[:frameLen-crcSize]
		gotCRC := binary.BigEndian.Uint32(frame[frameLen-crcSize:])
		if crc32.ChecksumIEEE(body) != gotCRC {
			// Checksum mismatch on the last frame is the signature of a torn
			// or partially overwritten append; earlier records remain valid.
			return records, nil
		}
		rec, err := decodeRecord(body)
		if err != nil {
			return records, fmt.Errorf("wal: decode record: %w", err)
		}
		records = append(records, rec)
	}
}

func encodeRecord(r *Record) ([]byte, error) {
	if len(r.TxnID) > maxTxnID {
		return nil, fmt.Errorf("wal: txn id too long")
	}
	// kind(1) seq(8) timestamp(8) txnLen(2) txn bytes payloadLen(4) payload
	size := 1 + 8 + 8 + 2 + len(r.TxnID) + 4 + len(r.Payload)
	buf := make([]byte, 0, size)
	buf = append(buf, byte(r.Kind))
	var tmp [8]byte
	binary.BigEndian.PutUint64(tmp[:], r.Seq)
	buf = append(buf, tmp[:]...)
	binary.BigEndian.PutUint64(tmp[:], uint64(r.Timestamp))
	buf = append(buf, tmp[:]...)
	var len2 [2]byte
	binary.BigEndian.PutUint16(len2[:], uint16(len(r.TxnID)))
	buf = append(buf, len2[:]...)
	buf = append(buf, r.TxnID...)
	var len4 [4]byte
	binary.BigEndian.PutUint32(len4[:], uint32(len(r.Payload)))
	buf = append(buf, len4[:]...)
	buf = append(buf, r.Payload...)
	return buf, nil
}

func decodeRecord(body []byte) (Record, error) {
	r := Record{}
	pos := 0
	if len(body) < 1+8+8+2+4 {
		return r, errors.New("body too short")
	}
	r.Kind = Kind(body[pos])
	pos++
	r.Seq = binary.BigEndian.Uint64(body[pos:])
	pos += 8
	r.Timestamp = int64(binary.BigEndian.Uint64(body[pos:]))
	pos += 8
	txnLen := int(binary.BigEndian.Uint16(body[pos:]))
	pos += 2
	if pos+txnLen > len(body) {
		return r, errors.New("truncated txn id")
	}
	r.TxnID = string(body[pos : pos+txnLen])
	pos += txnLen
	if pos+4 > len(body) {
		return r, errors.New("truncated payload length")
	}
	payloadLen := int(binary.BigEndian.Uint32(body[pos:]))
	pos += 4
	if pos+payloadLen != len(body) {
		return r, fmt.Errorf("payload length mismatch: declared %d, remaining %d", payloadLen, len(body)-pos)
	}
	r.Payload = append([]byte(nil), body[pos:pos+payloadLen]...)
	return r, nil
}

func writeFull(f *os.File, buf []byte) error {
	for len(buf) > 0 {
		n, err := f.Write(buf)
		if err != nil {
			return err
		}
		if n <= 0 {
			return io.ErrShortWrite
		}
		if n > len(buf) {
			return io.ErrShortWrite
		}
		buf = buf[n:]
	}
	return nil
}

func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}
