package vstore

import (
	"bufio"
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"syscall"
)

const (
	walFileName    = "vstore.wal"
	recHeaderSize  = 8 // uint32 payload length + uint32 payload CRC32
	maxPayloadSize = 1 << 26
)

// wal is an append-only write-ahead log. Every record is framed as
// [len uint32][crc32 uint32][payload], so a torn tail left by a power
// failure is detected during recovery and truncated away, leaving a
// consistent causal prefix.
//
// Appends go into one of two ping-pong buffers. The flusher swaps buffers
// under the store mutex, then writes and fsyncs the detached buffer outside
// the mutex, so fsync latency never blocks concurrent operations. Only the
// flusher (or Close, after the flusher stops) performs file IO, which keeps
// the on-disk record order identical to the append order.
type wal struct {
	f      *os.File
	bufs   [2][]byte
	active int
}

// openWAL opens (creating if needed) the WAL inside dir, replays every
// intact record through apply, and truncates any torn tail. It takes an
// exclusive advisory lock so two stores never share one directory.
func openWAL(dir string, apply func(payload []byte) error) (*wal, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}
	path := filepath.Join(dir, walFileName)
	_, statErr := os.Stat(path)
	fresh := os.IsNotExist(statErr)

	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0o644)
	if err != nil {
		return nil, err
	}
	if fresh {
		syncDir(dir)
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		f.Close()
		return nil, fmt.Errorf("vstore: directory %s is locked by another store: %w", dir, err)
	}

	good, err := replayWAL(f, apply)
	if err != nil {
		f.Close()
		return nil, err
	}
	if err := f.Truncate(good); err != nil {
		f.Close()
		return nil, err
	}
	if _, err := f.Seek(good, io.SeekStart); err != nil {
		f.Close()
		return nil, err
	}
	w := &wal{f: f}
	w.bufs[0] = make([]byte, 0, 1<<20)
	w.bufs[1] = make([]byte, 0, 1<<20)
	return w, nil
}

// replayWAL scans the file and applies every intact record, returning the
// offset of the first byte that is not part of a valid record.
func replayWAL(f *os.File, apply func(payload []byte) error) (int64, error) {
	if _, err := f.Seek(0, io.SeekStart); err != nil {
		return 0, err
	}
	br := bufio.NewReaderSize(f, 1<<20)
	var off int64
	hdr := make([]byte, recHeaderSize)
	for {
		if _, err := io.ReadFull(br, hdr); err != nil {
			if err == io.EOF || err == io.ErrUnexpectedEOF {
				return off, nil // clean end or torn header
			}
			return 0, err
		}
		n := binary.LittleEndian.Uint32(hdr[0:4])
		crc := binary.LittleEndian.Uint32(hdr[4:8])
		if n == 0 || n > maxPayloadSize {
			return off, nil // corrupt length: treat as torn tail
		}
		payload := make([]byte, n)
		if _, err := io.ReadFull(br, payload); err != nil {
			if err == io.EOF || err == io.ErrUnexpectedEOF {
				return off, nil // torn payload
			}
			return 0, err
		}
		if crc32.ChecksumIEEE(payload) != crc {
			return off, nil // corrupt payload: torn tail
		}
		if err := apply(payload); err != nil {
			return 0, err
		}
		off += recHeaderSize + int64(n)
	}
}

// append frames payload and queues it in the active buffer.
func (w *wal) append(payload []byte) {
	var hdr [recHeaderSize]byte
	binary.LittleEndian.PutUint32(hdr[0:4], uint32(len(payload)))
	binary.LittleEndian.PutUint32(hdr[4:8], crc32.ChecksumIEEE(payload))
	w.bufs[w.active] = append(w.bufs[w.active], hdr[:]...)
	w.bufs[w.active] = append(w.bufs[w.active], payload...)
}

// swap detaches the active buffer and returns it for writing.
func (w *wal) swap() []byte {
	b := w.bufs[w.active]
	w.active ^= 1
	w.bufs[w.active] = w.bufs[w.active][:0]
	return b
}

// writeAndSync writes buf to the file and fsyncs. After it returns nil,
// every record in buf survives a power failure.
func (w *wal) writeAndSync(buf []byte) error {
	if len(buf) == 0 {
		return nil
	}
	if _, err := w.f.Write(buf); err != nil {
		return err
	}
	return w.f.Sync()
}

// flushActive writes and fsyncs the active buffer (sync-every-write mode).
func (w *wal) flushActive() error {
	err := w.writeAndSync(w.bufs[w.active])
	w.bufs[w.active] = w.bufs[w.active][:0]
	return err
}

func (w *wal) close() error {
	syscall.Flock(int(w.f.Fd()), syscall.LOCK_UN)
	return w.f.Close()
}

func syncDir(dir string) {
	if d, err := os.Open(dir); err == nil {
		d.Sync()
		d.Close()
	}
}
