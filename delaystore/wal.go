package delaystore

import (
	"bufio"
	"encoding/binary"
	"errors"
	"hash/crc32"
	"io"
	"os"
)

// WAL record opcodes.
const (
	opAdd     byte = 1 // id + due + payload
	opCancel  byte = 2 // id
	opDeliver byte = 3 // id
	opTick    byte = 4 // wall-clock timestamp, used for rollback detection
)

const (
	frameHeaderSize = 8 // u32 payload length + u32 crc32(payload)
	maxFrameSize    = 256 << 20
	maxIDLen        = 1 << 16
)

var errCorruptFrame = errors.New("delaystore: corrupt wal frame")

// record is a single decoded WAL entry.
type record struct {
	op      byte
	id      string
	due     int64
	payload []byte
	tick    int64
}

// walWriter appends CRC-framed records to the active log segment.
type walWriter struct {
	f *os.File
	w *bufio.Writer
}

func openWAL(path string) (*walWriter, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		return nil, err
	}
	return &walWriter{f: f, w: bufio.NewWriterSize(f, 64<<10)}, nil
}

func (ww *walWriter) writeFrame(payload []byte) error {
	var hdr [frameHeaderSize]byte
	binary.LittleEndian.PutUint32(hdr[0:4], uint32(len(payload)))
	binary.LittleEndian.PutUint32(hdr[4:8], crc32.ChecksumIEEE(payload))
	if _, err := ww.w.Write(hdr[:]); err != nil {
		return err
	}
	_, err := ww.w.Write(payload)
	return err
}

func appendIDFrame(buf []byte, op byte, id string) []byte {
	var tmp [2]byte
	binary.LittleEndian.PutUint16(tmp[:], uint16(len(id)))
	buf = append(buf, op)
	buf = append(buf, tmp[:]...)
	return append(buf, id...)
}

func (ww *walWriter) appendAdd(id string, due int64, payload []byte) error {
	buf := make([]byte, 0, 1+2+len(id)+8+4+len(payload))
	buf = appendIDFrame(buf, opAdd, id)
	var tmp [12]byte
	binary.LittleEndian.PutUint64(tmp[0:8], uint64(due))
	binary.LittleEndian.PutUint32(tmp[8:12], uint32(len(payload)))
	buf = append(buf, tmp[:]...)
	buf = append(buf, payload...)
	return ww.writeFrame(buf)
}

func (ww *walWriter) appendCancel(id string) error {
	return ww.writeFrame(appendIDFrame(make([]byte, 0, 3+len(id)), opCancel, id))
}

func (ww *walWriter) appendDeliver(id string) error {
	return ww.writeFrame(appendIDFrame(make([]byte, 0, 3+len(id)), opDeliver, id))
}

func (ww *walWriter) appendTick(unixNano int64) error {
	var buf [9]byte
	buf[0] = opTick
	binary.LittleEndian.PutUint64(buf[1:], uint64(unixNano))
	return ww.writeFrame(buf[:])
}

// flush pushes buffered bytes to the kernel. A process restart preserves
// everything flushed; fsync is only needed to survive OS/power failure.
func (ww *walWriter) flush() error {
	return ww.w.Flush()
}

func (ww *walWriter) sync() error {
	if err := ww.w.Flush(); err != nil {
		return err
	}
	return ww.f.Sync()
}

func (ww *walWriter) close() error {
	if err := ww.w.Flush(); err != nil {
		_ = ww.f.Close()
		return err
	}
	return ww.f.Close()
}

// replayWAL decodes every intact frame in path and hands it to fn. A torn or
// corrupt tail (crash mid-write) terminates replay silently; frames already
// decoded remain valid.
func replayWAL(path string, fn func(record) error) error {
	f, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	defer f.Close()

	r := bufio.NewReaderSize(f, 1<<20)
	var hdr [frameHeaderSize]byte
	for {
		if _, err := io.ReadFull(r, hdr[:]); err != nil {
			if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
				return nil
			}
			return err
		}
		n := binary.LittleEndian.Uint32(hdr[0:4])
		crc := binary.LittleEndian.Uint32(hdr[4:8])
		if n == 0 || n > maxFrameSize {
			return nil
		}
		buf := make([]byte, n)
		if _, err := io.ReadFull(r, buf); err != nil {
			if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
				return nil
			}
			return err
		}
		if crc32.ChecksumIEEE(buf) != crc {
			return nil
		}
		rec, err := decodeRecord(buf)
		if err != nil {
			return nil
		}
		if err := fn(rec); err != nil {
			return err
		}
	}
}

func decodeRecord(buf []byte) (record, error) {
	if len(buf) < 1 {
		return record{}, errCorruptFrame
	}
	rec := record{op: buf[0]}
	rest := buf[1:]
	switch rec.op {
	case opAdd:
		id, rest, ok := readID(rest)
		if !ok || len(rest) < 12 {
			return record{}, errCorruptFrame
		}
		rec.id = id
		rec.due = int64(binary.LittleEndian.Uint64(rest[0:8]))
		plen := binary.LittleEndian.Uint32(rest[8:12])
		rest = rest[12:]
		if uint32(len(rest)) != plen {
			return record{}, errCorruptFrame
		}
		rec.payload = rest
	case opCancel, opDeliver:
		id, rest, ok := readID(rest)
		if !ok || len(rest) != 0 {
			return record{}, errCorruptFrame
		}
		rec.id = id
	case opTick:
		if len(rest) != 8 {
			return record{}, errCorruptFrame
		}
		rec.tick = int64(binary.LittleEndian.Uint64(rest))
	default:
		return record{}, errCorruptFrame
	}
	return rec, nil
}

func readID(buf []byte) (string, []byte, bool) {
	if len(buf) < 2 {
		return "", nil, false
	}
	n := binary.LittleEndian.Uint16(buf[0:2])
	if len(buf) < 2+int(n) {
		return "", nil, false
	}
	return string(buf[2 : 2+n]), buf[2+n:], true
}
