package intervalstats

import (
	"bufio"
	"encoding/binary"
	"hash/crc32"
	"io"
	"os"
)

const (
	walMagic   = "ISTATWAL"
	recAdd     = 1
	recPrune   = 2
	maxRecSize = 1 << 20
)

var castagnoli = crc32.MakeTable(crc32.Castagnoli)

// walWriter appends CRC-protected records to the write-ahead log.
// Record layout: [4B payload length][4B crc32c(payload)][payload].
// Add payload:   [1B type][8B version][2B keylen][key][8B delta]
// Prune payload: [1B type][8B prunedBelow]
type walWriter struct {
	f       *os.File
	buf     *bufio.Writer
	scratch []byte
}

func newWALWriter(f *os.File, bufSize int) *walWriter {
	if bufSize <= 0 {
		bufSize = 1 << 18
	}
	return &walWriter{f: f, buf: bufio.NewWriterSize(f, bufSize)}
}

func (w *walWriter) writeRecord(payload []byte) error {
	var hdr [8]byte
	binary.LittleEndian.PutUint32(hdr[0:4], uint32(len(payload)))
	binary.LittleEndian.PutUint32(hdr[4:8], crc32.Checksum(payload, castagnoli))
	if _, err := w.buf.Write(hdr[:]); err != nil {
		return err
	}
	_, err := w.buf.Write(payload)
	return err
}

func (w *walWriter) appendAdd(version uint64, key string, delta int64) error {
	need := 19 + len(key)
	if cap(w.scratch) < need {
		w.scratch = make([]byte, need)
	}
	p := w.scratch[:need]
	p[0] = recAdd
	binary.LittleEndian.PutUint64(p[1:9], version)
	binary.LittleEndian.PutUint16(p[9:11], uint16(len(key)))
	copy(p[11:], key)
	binary.LittleEndian.PutUint64(p[11+len(key):], uint64(delta))
	return w.writeRecord(p)
}

func (w *walWriter) appendPrune(prunedBelow uint64) error {
	var p [9]byte
	p[0] = recPrune
	binary.LittleEndian.PutUint64(p[1:9], prunedBelow)
	return w.writeRecord(p[:])
}

func (w *walWriter) flush() error { return w.buf.Flush() }

func (w *walWriter) sync() error {
	if err := w.buf.Flush(); err != nil {
		return err
	}
	return w.f.Sync()
}

// recoverWAL replays all intact records in f and returns the offset of the
// end of the last valid record. Replay stops at the first missing, torn or
// corrupt record; the caller truncates the file at the returned offset so
// the log is always a consistent prefix of the version history.
func recoverWAL(f *os.File, apply func(payload []byte)) (int64, error) {
	if _, err := f.Seek(0, io.SeekStart); err != nil {
		return 0, err
	}
	var magic [8]byte
	_, err := io.ReadFull(f, magic[:])
	switch {
	case err == io.EOF:
		// Fresh file: write the header.
		if _, werr := f.WriteAt([]byte(walMagic), 0); werr != nil {
			return 0, werr
		}
		return int64(len(walMagic)), nil
	case err == io.ErrUnexpectedEOF || string(magic[:]) != walMagic:
		// Torn or foreign header: reset the log to just the header.
		if _, werr := f.WriteAt([]byte(walMagic), 0); werr != nil {
			return 0, werr
		}
		return int64(len(walMagic)), nil
	case err != nil:
		return 0, err
	}
	off := int64(len(walMagic))
	br := bufio.NewReaderSize(f, 1<<16)
	var hdr [8]byte
	for {
		if _, err := io.ReadFull(br, hdr[:]); err != nil {
			break // clean EOF or torn record header
		}
		plen := binary.LittleEndian.Uint32(hdr[0:4])
		crc := binary.LittleEndian.Uint32(hdr[4:8])
		if plen < 1 || plen > maxRecSize {
			break
		}
		payload := make([]byte, plen)
		if _, err := io.ReadFull(br, payload); err != nil {
			break // torn record payload
		}
		if crc32.Checksum(payload, castagnoli) != crc {
			break // corrupt record: truncate here
		}
		apply(payload)
		off += 8 + int64(plen)
	}
	return off, nil
}
