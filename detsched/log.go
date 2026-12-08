package detsched

import (
	"bufio"
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"sync"
)

// logMagic is the fixed on-disk header. It carries no timestamps, node
// identifiers or other environment-dependent data, so a log is portable
// across nodes byte for byte.
var logMagic = [4]byte{'D', 'S', 'L', '1'}

// ErrTruncated is returned by ReadAll when the final record is only partially
// present (a torn tail left by a crash mid-write). Every record preceding the
// torn tail is fully checksummed and safe to replay.
var ErrTruncated = errors.New("detsched: sequencing log ends with a truncated (torn) record")

// KV is one key/value write declared by a transaction. Empty values are valid.
type KV struct {
	Key   []byte
	Value []byte
}

// Record is one immutable, globally ordered scheduling-log entry.
//
// Seq is the dense global logical sequence number starting at 1. Reads is the
// read-set and Writes the write-set. Sets are treated as sets: duplicate keys
// inside one transaction are ignored while building the dependency graph. A
// record with an empty write set is read-only and mutates no state on replay.
type Record struct {
	Seq    uint64
	Reads  [][]byte
	Writes []KV
}

// Clone returns a deep copy so callers may reuse the buffers they passed in
// without mutating the durable log copy.
func (r Record) Clone() Record {
	c := Record{Seq: r.Seq}
	if len(r.Reads) > 0 {
		c.Reads = make([][]byte, len(r.Reads))
		for i, k := range r.Reads {
			c.Reads[i] = append([]byte(nil), k...)
		}
	}
	if len(r.Writes) > 0 {
		c.Writes = make([]KV, len(r.Writes))
		for i, w := range r.Writes {
			c.Writes[i] = KV{
				Key:   append([]byte(nil), w.Key...),
				Value: append([]byte(nil), w.Value...),
			}
		}
	}
	return c
}

// LogOption configures an opened sequencing log.
type LogOption func(*Log)

// WithSync controls whether fsync is issued after each Append/AppendBatch.
//
// Durable mode (the default) models the requirement that a record is persisted
// before its transaction may execute. Throughput-oriented and ephemeral replay
// setups may pass WithSync(false); ordering then relies on process-level write
// ordering rather than a power-loss barrier.
func WithSync(sync bool) LogOption {
	return func(l *Log) { l.sync = sync }
}

// WithWriteBuffer sets the group-commit buffer size in bytes. Zero disables
// buffering and writes every frame straight to the file.
func WithWriteBuffer(bytes int) LogOption {
	return func(l *Log) { l.bufSize = bytes }
}

// Log is an append-only immutable Deterministic Sequencing Log backed by one
// file. Appends are serialized by a mutex and receive dense, gap-free seqs.
type Log struct {
	mu      sync.Mutex
	f       *os.File
	w       *bufio.Writer
	bufSize int
	sync    bool
	next    uint64
}

var crcTable = crc32.MakeTable(crc32.Castagnoli)

// OpenLog opens (creating if needed) the sequencing log at path. An existing
// file is validated and its record count determines the next sequence number,
// so a restarted node continues its global sequence without gaps.
func OpenLog(path string, opts ...LogOption) (*Log, error) {
	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o600)
	if err != nil {
		return nil, err
	}
	l := &Log{f: f, sync: true, bufSize: 1 << 16}
	for _, opt := range opts {
		opt(l)
	}

	st, err := f.Stat()
	if err != nil {
		_ = f.Close()
		return nil, err
	}
	switch size := st.Size(); {
	case size == 0:
		if _, err := f.Write(logMagic[:]); err != nil {
			_ = f.Close()
			return nil, err
		}
	case size < int64(len(logMagic)):
		_ = f.Close()
		return nil, fmt.Errorf("detsched: log header is corrupt")
	default:
		hdr := make([]byte, len(logMagic))
		if _, err := f.ReadAt(hdr, 0); err != nil {
			_ = f.Close()
			return nil, err
		}
		if hdr[0] != logMagic[0] || hdr[1] != logMagic[1] || hdr[2] != logMagic[2] || hdr[3] != logMagic[3] {
			_ = f.Close()
			return nil, fmt.Errorf("detsched: not a deterministic sequencing log (bad magic)")
		}
	}

	if l.bufSize > 0 {
		l.w = bufio.NewWriterSize(f, l.bufSize)
	}

	recs, err := readRecords(f)
	if err != nil {
		_ = f.Close()
		return nil, err
	}
	l.next = uint64(len(recs)) + 1
	if l.sync {
		if err := f.Sync(); err != nil {
			_ = f.Close()
			return nil, err
		}
	}
	return l, nil
}

// NextSeq returns the sequence number the next appended record will receive.
func (l *Log) NextSeq() uint64 {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.next
}

// Len returns the number of durable records currently in the log.
func (l *Log) Len() int {
	l.mu.Lock()
	defer l.mu.Unlock()
	return int(l.next - 1)
}

// Append assigns the next global sequence number to one transaction and
// durably appends it. The returned record carries the assigned Seq.
func (l *Log) Append(reads [][]byte, writes []KV) (Record, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	rec := Record{Seq: l.next, Reads: reads, Writes: writes}.Clone()
	if err := l.writeLocked(rec); err != nil {
		return Record{}, err
	}
	if err := l.flushLocked(); err != nil {
		return Record{}, err
	}
	l.next++
	return rec, nil
}

// AppendBatch sequences a concurrently arriving batch atomically relative to
// other appenders: the batch receives a contiguous sequence range in slice
// order and is persisted as one group commit before any transaction may
// execute. Deep copies preserve log immutability against caller reuse.
func (l *Log) AppendBatch(batch []Record) ([]Record, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	out := make([]Record, len(batch))
	for i := range batch {
		out[i] = batch[i].Clone()
		out[i].Seq = l.next + uint64(i)
	}
	for _, rec := range out {
		if err := l.writeLocked(rec); err != nil {
			return nil, err
		}
	}
	if err := l.flushLocked(); err != nil {
		return nil, err
	}
	l.next += uint64(len(out))
	return out, nil
}

// writeLocked appends one framed record. On-disk frame:
//
//	uint32 bodyLen | body
//
// where body is:
//
//	uint32 crc32(castagnoli, payload) | payload
//
// and payload is the little-endian encoding of Seq, Reads and Writes.
func (l *Log) writeLocked(rec Record) error {
	payload := encodeRecord(rec, nil)
	frame := make([]byte, 4+4+len(payload))
	binary.LittleEndian.PutUint32(frame, uint32(4+len(payload)))
	binary.LittleEndian.PutUint32(frame[4:], crc32.Checksum(payload, crcTable))
	copy(frame[8:], payload)
	if l.w != nil {
		_, err := l.w.Write(frame)
		return err
	}
	_, err := l.f.Write(frame)
	return err
}

func (l *Log) flushLocked() error {
	if l.w != nil {
		if err := l.w.Flush(); err != nil {
			return err
		}
	}
	if l.sync {
		return l.f.Sync()
	}
	return nil
}

// Close flushes buffered frames, issues a final fsync and releases the file.
func (l *Log) Close() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.w != nil {
		if err := l.w.Flush(); err != nil {
			return err
		}
	}
	if l.sync {
		if err := l.f.Sync(); err != nil {
			return err
		}
	}
	return l.f.Close()
}

// ReadAll reads every durable record from the log at path in sequence order.
// A torn final frame reports ErrTruncated together with all intact records;
// any other corruption (bad magic, CRC mismatch, sequence gap) is a hard
// error because the deterministic prefix is no longer trustworthy.
func ReadAll(path string) ([]Record, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return readRecords(f)
}

func readRecords(f *os.File) ([]Record, error) {
	if _, err := f.Seek(int64(len(logMagic)), io.SeekStart); err != nil {
		return nil, err
	}
	r := bufio.NewReader(f)
	var recs []Record
	var lenBuf [4]byte
	for {
		if _, err := io.ReadFull(r, lenBuf[:]); err != nil {
			if errors.Is(err, io.EOF) {
				return recs, nil
			}
			if errors.Is(err, io.ErrUnexpectedEOF) {
				return recs, ErrTruncated
			}
			return nil, err
		}
		bodyLen := binary.LittleEndian.Uint32(lenBuf[:])
		if bodyLen < 4 {
			return nil, fmt.Errorf("detsched: impossible frame length %d", bodyLen)
		}
		body := make([]byte, bodyLen)
		if _, err := io.ReadFull(r, body); err != nil {
			return recs, ErrTruncated
		}
		want := binary.LittleEndian.Uint32(body[:4])
		payload := body[4:]
		if got := crc32.Checksum(payload, crcTable); got != want {
			return nil, fmt.Errorf("detsched: record %d CRC mismatch", len(recs)+1)
		}
		rec, err := decodeRecord(payload)
		if err != nil {
			return nil, err
		}
		if rec.Seq != uint64(len(recs)+1) {
			return nil, fmt.Errorf("detsched: sequence gap: want %d, log has %d", len(recs)+1, rec.Seq)
		}
		recs = append(recs, rec)
	}
}

// encodeRecord appends the deterministic little-endian encoding of rec to dst:
//
//	u64 seq | u32 nReads | nReads*(u32 len + key)
//	       | u32 nWrites | nWrites*(u32 klen + key + u32 vlen + val)
func encodeRecord(rec Record, dst []byte) []byte {
	var buf [8]byte
	binary.LittleEndian.PutUint64(buf[:], rec.Seq)
	dst = append(dst, buf[:]...)

	binary.LittleEndian.PutUint32(buf[:4], uint32(len(rec.Reads)))
	dst = append(dst, buf[:4]...)
	for _, k := range rec.Reads {
		binary.LittleEndian.PutUint32(buf[:4], uint32(len(k)))
		dst = append(dst, buf[:4]...)
		dst = append(dst, k...)
	}

	binary.LittleEndian.PutUint32(buf[:4], uint32(len(rec.Writes)))
	dst = append(dst, buf[:4]...)
	for _, w := range rec.Writes {
		binary.LittleEndian.PutUint32(buf[:4], uint32(len(w.Key)))
		dst = append(dst, buf[:4]...)
		dst = append(dst, w.Key...)
		binary.LittleEndian.PutUint32(buf[:4], uint32(len(w.Value)))
		dst = append(dst, buf[:4]...)
		dst = append(dst, w.Value...)
	}
	return dst
}

func decodeRecord(p []byte) (Record, error) {
	rec := Record{}
	if len(p) < 12 {
		return rec, errors.New("detsched: record payload too short")
	}
	rec.Seq = binary.LittleEndian.Uint64(p)
	off := 8

	nReads := binary.LittleEndian.Uint32(p[off:])
	off += 4
	rec.Reads = make([][]byte, nReads)
	for i := range rec.Reads {
		k, n, err := takeBytes(p, off)
		if err != nil {
			return rec, err
		}
		rec.Reads[i] = k
		off = n
	}

	if off+4 > len(p) {
		return rec, errors.New("detsched: corrupt write-set count")
	}
	nWrites := binary.LittleEndian.Uint32(p[off:])
	off += 4
	rec.Writes = make([]KV, nWrites)
	for i := range rec.Writes {
		k, n, err := takeBytes(p, off)
		if err != nil {
			return rec, err
		}
		off = n
		v, n, err := takeBytes(p, off)
		if err != nil {
			return rec, err
		}
		off = n
		rec.Writes[i] = KV{Key: k, Value: v}
	}
	if off != len(p) {
		return rec, errors.New("detsched: trailing bytes in record payload")
	}
	return rec, nil
}

// takeBytes reads a u32-length-prefixed byte slice starting at off and returns
// a copy together with the new offset.
func takeBytes(p []byte, off int) ([]byte, int, error) {
	if off+4 > len(p) {
		return nil, off, errors.New("detsched: truncated length prefix")
	}
	n := int(binary.LittleEndian.Uint32(p[off:]))
	off += 4
	if off+n > len(p) {
		return nil, off, errors.New("detsched: truncated byte field")
	}
	return append([]byte(nil), p[off:off+n]...), off + n, nil
}
