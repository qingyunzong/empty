package dedup

import (
	"bufio"
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"sync"
	"sync/atomic"
)

const (
	walMagic      = "PSDWAL01"
	walVersion    = uint32(1)
	walHeaderSize = 8 + 4 + 8
	frameHeader   = 8
	payloadFixed  = 1 + 8 + 8 + 4
	walBufferSize = 64 << 10

	opPut    = byte(1)
	opDelete = byte(2)
)

var castagnoli = crc32.MakeTable(crc32.Castagnoli)

type walRecord struct {
	seq       uint64
	op        byte
	expiresAt int64
	key       string
}

type wal struct {
	f    *os.File
	path string

	mu           sync.Mutex
	cond         *sync.Cond
	active       []byte
	spare        []byte
	pendingBytes int
	maxPending   int
	maxRecord    uint32
	ack          AckMode

	baseSeq    uint64
	nextSeq    uint64
	writtenSeq uint64
	syncedSeq  uint64
	writeOff   int64
	size       atomic.Int64
	fatal      error
	stop       bool
	writeDone  chan struct{}
	syncDone   chan struct{}
}

type walRecovery struct {
	baseSeq        uint64
	lastSeq        uint64
	replayed       uint64
	truncatedBytes int64
}

func encodeWALHeader(dst []byte, base uint64) {
	copy(dst[0:8], walMagic)
	binary.LittleEndian.PutUint32(dst[8:12], walVersion)
	binary.LittleEndian.PutUint64(dst[12:20], base)
}

func decodeWALHeader(src []byte) (uint64, error) {
	if len(src) != walHeaderSize || string(src[0:8]) != walMagic {
		return 0, ErrCorruptWAL
	}
	if binary.LittleEndian.Uint32(src[8:12]) != walVersion {
		return 0, fmt.Errorf("%w: unsupported version %d", ErrCorruptWAL, binary.LittleEndian.Uint32(src[8:12]))
	}
	return binary.LittleEndian.Uint64(src[12:20]), nil
}

func decodePayload(p []byte, maxRecord uint32) (walRecord, bool) {
	if len(p) < payloadFixed {
		return walRecord{}, false
	}
	op := p[0]
	if op != opPut && op != opDelete {
		return walRecord{}, false
	}
	seq := binary.LittleEndian.Uint64(p[1:9])
	if seq == 0 {
		return walRecord{}, false
	}
	expiresAt := int64(binary.LittleEndian.Uint64(p[9:17]))
	keyLen := binary.LittleEndian.Uint32(p[17:21])
	if keyLen > maxRecord || uint64(payloadFixed)+uint64(keyLen) != uint64(len(p)) {
		return walRecord{}, false
	}
	return walRecord{
		seq:       seq,
		op:        op,
		expiresAt: expiresAt,
		key:       string(p[21:]),
	}, true
}

// openWAL opens, recovers, truncates an invalid tail, and starts the group
// commit goroutine. base is used only when a new or torn-down file has to be
// initialized.
func openWAL(path string, base uint64, opt Options, apply func(walRecord) error) (*wal, walRecovery, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, opt.FileMode)
	if err != nil {
		return nil, walRecovery{}, fmt.Errorf("dedup: open WAL: %w", err)
	}
	ok := false
	defer func() {
		if !ok {
			f.Close()
		}
	}()

	info, err := f.Stat()
	if err != nil {
		return nil, walRecovery{}, fmt.Errorf("dedup: stat WAL: %w", err)
	}
	size := info.Size()
	header := make([]byte, walHeaderSize)

	created := false
	if size == 0 || size < walHeaderSize {
		// A short header cannot contain a complete record. Treat it as a
		// torn file creation and start a fresh, empty log.
		if err := f.Truncate(0); err != nil {
			return nil, walRecovery{}, fmt.Errorf("dedup: truncate torn WAL header: %w", err)
		}
		encodeWALHeader(header, base)
		if err := writeFullAt(f, header, 0); err != nil {
			return nil, walRecovery{}, fmt.Errorf("dedup: write WAL header: %w", err)
		}
		if err := f.Sync(); err != nil {
			return nil, walRecovery{}, fmt.Errorf("dedup: sync WAL header: %w", err)
		}
		size = walHeaderSize
		created = true
	} else {
		if _, err := io.ReadFull(io.NewSectionReader(f, 0, walHeaderSize), header); err != nil {
			return nil, walRecovery{}, fmt.Errorf("dedup: read WAL header: %w", err)
		}
		base, err = decodeWALHeader(header)
		if err != nil {
			return nil, walRecovery{}, err
		}
	}

	lastSeq, replayed, truncated, err := scanWAL(f, size, base, opt.MaxRecordBytes, apply)
	if err != nil {
		return nil, walRecovery{}, err
	}
	validSize := size - truncated
	if truncated > 0 {
		if err := f.Truncate(validSize); err != nil {
			return nil, walRecovery{}, fmt.Errorf("dedup: truncate corrupt WAL tail: %w", err)
		}
		if err := f.Sync(); err != nil {
			return nil, walRecovery{}, fmt.Errorf("dedup: sync truncated WAL: %w", err)
		}
	}
	if created {
		if err := syncDir(dirOf(path)); err != nil {
			return nil, walRecovery{}, fmt.Errorf("dedup: sync ledger directory: %w", err)
		}
	}

	next := lastSeq
	if base > next {
		next = base
	}
	next++
	w := &wal{
		f:          f,
		path:       path,
		active:     make([]byte, 0, walBufferSize),
		maxPending: opt.MaxPendingBytes,
		maxRecord:  opt.MaxRecordBytes,
		ack:        opt.Ack,
		baseSeq:    base,
		nextSeq:    next,
		writtenSeq: next - 1,
		syncedSeq:  next - 1,
		writeOff:   validSize,
		writeDone:  make(chan struct{}),
		syncDone:   make(chan struct{}),
	}
	w.size.Store(validSize)
	w.cond = sync.NewCond(&w.mu)
	ok = true
	go w.writeLoop()
	go w.syncLoop()

	return w, walRecovery{
		baseSeq:        base,
		lastSeq:        lastSeq,
		replayed:       replayed,
		truncatedBytes: truncated,
	}, nil
}

func scanWAL(f *os.File, size int64, base uint64, maxRecord uint32, apply func(walRecord) error) (uint64, uint64, int64, error) {
	if size < walHeaderSize {
		return base, 0, 0, nil
	}
	r := bufio.NewReaderSize(io.NewSectionReader(f, walHeaderSize, size-walHeaderSize), 256<<10)
	var frame [frameHeader]byte
	off := int64(walHeaderSize)
	validEnd := off
	last := base
	var replayed uint64

	for {
		n, err := io.ReadFull(r, frame[:])
		if err == io.EOF && n == 0 {
			break
		}
		if err != nil {
			break
		}
		payloadLen := binary.LittleEndian.Uint32(frame[0:4])
		wantCRC := binary.LittleEndian.Uint32(frame[4:8])
		if payloadLen < payloadFixed || payloadLen > maxRecord {
			break
		}
		payload := make([]byte, payloadLen)
		if _, err := io.ReadFull(r, payload); err != nil {
			break
		}
		if crc32.Checksum(payload, castagnoli) != wantCRC {
			break
		}
		rec, ok := decodePayload(payload, maxRecord)
		if !ok || rec.seq != last+1 {
			break
		}
		if apply != nil {
			if err := apply(rec); err != nil {
				return last, replayed, size - validEnd, err
			}
		}
		last = rec.seq
		replayed++
		off += int64(frameHeader) + int64(payloadLen)
		validEnd = off
	}
	return last, replayed, size - validEnd, nil
}

func (w *wal) append(op byte, key string, expiresAt int64) (uint64, error) {
	return w.appendMode(op, key, expiresAt, w.ack, true)
}

func (w *wal) appendMode(op byte, key string, expiresAt int64, ack AckMode, wake bool) (uint64, error) {
	if len(key) > int(w.maxRecord)-payloadFixed {
		return 0, ErrKeyTooLarge
	}
	payloadLen := payloadFixed + len(key)
	frameLen := frameHeader + payloadLen

	w.mu.Lock()
	defer w.mu.Unlock()

	for {
		if w.fatal != nil {
			return 0, w.fatal
		}
		if w.stop {
			return 0, ErrClosed
		}
		if frameLen > w.maxPending || w.pendingBytes+frameLen <= w.maxPending {
			break
		}
		w.cond.Broadcast()
		w.cond.Wait()
	}

	seq := w.nextSeq
	w.nextSeq++

	start := len(w.active)
	need := start + frameLen
	if need > cap(w.active) {
		newCap := cap(w.active) * 2
		if newCap < need {
			newCap = need
		}
		buf := make([]byte, len(w.active), newCap)
		copy(buf, w.active)
		w.active = buf
	}
	w.active = w.active[:need]
	buf := w.active[start:need]

	binary.LittleEndian.PutUint32(buf[0:4], uint32(payloadLen))
	p := buf[frameHeader:]
	p[0] = op
	binary.LittleEndian.PutUint64(p[1:9], seq)
	binary.LittleEndian.PutUint64(p[9:17], uint64(expiresAt))
	binary.LittleEndian.PutUint32(p[17:21], uint32(len(key)))
	copy(p[21:], key)
	binary.LittleEndian.PutUint32(buf[4:8], crc32.Checksum(p, castagnoli))

	w.pendingBytes += frameLen
	if wake {
		w.cond.Broadcast()
	}

	switch ack {
	case AckBuffered:
		return seq, nil
	case AckWritten:
		for w.writtenSeq < seq && w.fatal == nil && !w.stop {
			w.cond.Wait()
		}
		if w.fatal != nil {
			return seq, w.fatal
		}
		if w.writtenSeq < seq {
			return seq, ErrClosed
		}
	default:
		for w.syncedSeq < seq && w.fatal == nil && !w.stop {
			w.cond.Wait()
		}
		if w.fatal != nil {
			return seq, w.fatal
		}
		if w.syncedSeq < seq {
			return seq, ErrClosed
		}
	}
	return seq, nil
}

func (w *wal) kick() {
	w.mu.Lock()
	w.cond.Broadcast()
	w.mu.Unlock()
}

func (w *wal) writeLoop() {
	defer close(w.writeDone)
	for {
		w.mu.Lock()
		for len(w.active) == 0 && !w.stop && w.fatal == nil {
			w.cond.Wait()
		}
		if w.fatal != nil || (len(w.active) == 0 && w.stop) {
			w.mu.Unlock()
			return
		}

		buf := w.active
		if w.spare != nil {
			w.active = w.spare[:0]
			w.spare = nil
		} else {
			w.active = make([]byte, 0, walBufferSize)
		}
		endSeq := w.nextSeq - 1
		off := w.writeOff
		w.mu.Unlock()

		err := writeFullAt(w.f, buf, off)
		w.mu.Lock()
		w.pendingBytes -= len(buf)
		if err != nil {
			w.fatal = fmt.Errorf("dedup: write WAL: %w", err)
			w.cond.Broadcast()
			w.mu.Unlock()
			return
		}
		w.writeOff = off + int64(len(buf))
		w.size.Store(w.writeOff)
		w.writtenSeq = endSeq
		w.spare = buf[:0]
		w.cond.Broadcast()
		w.mu.Unlock()
	}
}

func (w *wal) syncLoop() {
	defer close(w.syncDone)
	for {
		w.mu.Lock()
		for !w.stop && w.fatal == nil && w.writtenSeq <= w.syncedSeq {
			w.cond.Wait()
		}
		if w.fatal != nil || (w.stop && w.writtenSeq <= w.syncedSeq) {
			w.mu.Unlock()
			return
		}
		target := w.writtenSeq
		w.mu.Unlock()

		err := syncFileData(w.f)
		w.mu.Lock()
		if err != nil {
			w.fatal = fmt.Errorf("dedup: sync WAL: %w", err)
		} else if target > w.syncedSeq {
			w.syncedSeq = target
		}
		w.cond.Broadcast()
		w.mu.Unlock()
	}
}

func (w *wal) sync() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	target := w.nextSeq - 1
	for w.syncedSeq < target && w.fatal == nil {
		w.cond.Broadcast()
		w.cond.Wait()
	}
	return w.fatal
}

func (w *wal) close() error {
	w.mu.Lock()
	target := w.nextSeq - 1
	w.cond.Broadcast()
	for w.syncedSeq < target && w.fatal == nil {
		w.cond.Wait()
	}
	err := w.fatal
	w.stop = true
	w.cond.Broadcast()
	w.mu.Unlock()

	<-w.writeDone
	<-w.syncDone
	closeErr := w.f.Close()
	if err != nil {
		return errors.Join(err, closeErr)
	}
	return closeErr
}

func (w *wal) lastSeq() uint64 {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.nextSeq - 1
}

func (w *wal) pending() int {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.pendingBytes
}

func (w *wal) stats() (size int64, lastSeq uint64, pending int, err error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.size.Load(), w.nextSeq - 1, w.pendingBytes, w.fatal
}
