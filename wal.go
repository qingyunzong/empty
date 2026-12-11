package delayidx

import (
	"encoding/binary"
	"fmt"
	"os"
)

const maxScanRecord = 1<<31 - 1

type wal struct {
	path      string
	gen       uint64
	baseLSN   uint64
	file      *os.File
	mf        *mappedFile
	data      []byte
	end       int
	initial   int64
	maxSize   int64
	maxRecord int
}

func createWAL(path string, gen, baseLSN uint64, initial, maxSize int64, maxRecord int) (*wal, error) {
	if initial < walHeaderSize {
		initial = walHeaderSize
	}
	if maxSize < initial {
		maxSize = initial
	}
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return nil, err
	}
	if err := file.Truncate(initial); err != nil {
		file.Close()
		return nil, err
	}
	var hdr [walHeaderSize]byte
	putWALHeader(hdr[:], gen, baseLSN)
	if _, err := file.WriteAt(hdr[:], 0); err != nil {
		file.Close()
		return nil, err
	}
	if err := file.Sync(); err != nil {
		file.Close()
		return nil, err
	}
	mf, err := mapFile(file, initial)
	if err != nil {
		file.Close()
		return nil, err
	}
	return &wal{
		path:      path,
		gen:       gen,
		baseLSN:   baseLSN,
		file:      file,
		mf:        mf,
		data:      mf.data,
		end:       walHeaderSize,
		initial:   initial,
		maxSize:   maxSize,
		maxRecord: maxRecord,
	}, nil
}

// openWAL validates the header, replays the longest valid record prefix, and
// discards a torn or corrupt tail. It returns the last applied LSN.
func openWAL(path string, gen, baseLSN uint64, initial, maxSize int64, maxRecord int, apply func(recordPrefix, []byte) error) (*wal, uint64, error) {
	file, err := os.OpenFile(path, os.O_RDWR, 0o600)
	if err != nil {
		return nil, 0, err
	}
	st, err := file.Stat()
	if err != nil {
		file.Close()
		return nil, 0, err
	}
	size := st.Size()
	if size < walHeaderSize {
		file.Close()
		return nil, 0, fmt.Errorf("%w: short WAL header", ErrCorrupt)
	}
	mf, err := mapFile(file, size)
	if err != nil {
		file.Close()
		return nil, 0, err
	}
	if !validWALHeader(mf.data, gen, baseLSN) {
		mf.closeMap()
		file.Close()
		return nil, 0, fmt.Errorf("%w: invalid WAL header", ErrCorrupt)
	}

	off := walHeaderSize
	expected := baseLSN
	last := baseLSN - 1
	for {
		r, body, ok := decodeRecord(mf.data[off:], maxRecord)
		if !ok {
			break
		}
		if r.lsn != expected {
			break
		}
		if err := apply(r, body); err != nil {
			break
		}
		last = r.lsn
		expected++
		off += int(r.total)
	}

	// Drop everything after the last valid record. Truncating to zero and
	// growing again also clears any stale bytes from a torn record, so a
	// later append cannot accidentally make them look valid.
	if err := mf.closeMap(); err != nil {
		file.Close()
		return nil, 0, err
	}
	if initial < walHeaderSize {
		initial = walHeaderSize
	}
	if maxSize < initial {
		maxSize = initial
	}
	capacity := size
	if capacity < initial {
		capacity = initial
	}
	if capacity > maxSize {
		capacity = maxSize
	}
	if int64(off) > capacity {
		capacity = int64(off)
	}
	if err := file.Truncate(int64(off)); err != nil {
		file.Close()
		return nil, 0, err
	}
	if err := file.Truncate(capacity); err != nil {
		file.Close()
		return nil, 0, err
	}
	mf, err = mapFile(file, capacity)
	if err != nil {
		file.Close()
		return nil, 0, err
	}
	return &wal{
		path:      path,
		gen:       gen,
		baseLSN:   baseLSN,
		file:      file,
		mf:        mf,
		data:      mf.data,
		end:       off,
		initial:   initial,
		maxSize:   maxSize,
		maxRecord: maxRecord,
	}, last, nil
}

func (w *wal) appendRecord(rec []byte) error {
	n := len(rec)
	if n < recordHeaderSize {
		return ErrRecordTooLarge
	}
	if w.end+n > len(w.data) {
		return ErrWALFull
	}
	// The CRC is written last. A process killed midway leaves a record
	// that fails checksum validation during recovery.
	copy(w.data[w.end+4:w.end+n], rec[4:])
	copy(w.data[w.end:w.end+4], rec[0:4])
	if err := w.mf.commit(w.end, w.end+n); err != nil {
		return err
	}
	w.end += n
	return nil
}

func (w *wal) fits(n int) bool {
	return w.end+n <= len(w.data)
}

func (w *wal) grow(newSize int64) error {
	if newSize > w.maxSize {
		newSize = w.maxSize
	}
	if newSize <= int64(len(w.data)) {
		return ErrWALFull
	}
	if err := w.mf.closeMap(); err != nil {
		return err
	}
	if err := w.file.Truncate(newSize); err != nil {
		return err
	}
	mf, err := mapFile(w.file, newSize)
	if err != nil {
		return err
	}
	w.mf = mf
	w.data = mf.data
	return nil
}

func (w *wal) sync() error {
	return w.mf.sync(w.end)
}

func (w *wal) close() error {
	var first error
	if w.mf != nil {
		if err := w.mf.closeMap(); err != nil && first == nil {
			first = err
		}
		w.mf = nil
	}
	if w.file != nil {
		if err := w.file.Close(); err != nil && first == nil {
			first = err
		}
		w.file = nil
	}
	return first
}

func recordAckItems(body []byte) ([]ackItem, bool) {
	if len(body) < 4 {
		return nil, false
	}
	count := binary.LittleEndian.Uint32(body[0:4])
	if uint64(count) > uint64((len(body)-4)/10) {
		return nil, false
	}
	off := 4
	items := make([]ackItem, 0, count)
	for i := uint32(0); i < count; i++ {
		if off+10 > len(body) {
			return nil, false
		}
		rev := binary.LittleEndian.Uint64(body[off : off+8])
		keyLen := int(binary.LittleEndian.Uint16(body[off+8 : off+10]))
		off += 10
		if off+keyLen > len(body) {
			return nil, false
		}
		id := string(body[off : off+keyLen])
		off += keyLen
		items = append(items, ackItem{rev: rev, id: id})
	}
	if off != len(body) {
		return nil, false
	}
	return items, true
}
