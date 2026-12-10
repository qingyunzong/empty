package pagecache

import (
	"context"
	"io"
	"os"
	"path/filepath"
	"sync"
	"time"
)

const (
	walHeaderSize   = 32
	walOffMagic     = 0
	walOffID        = 4
	walOffLSN       = 12
	walOffLength    = 20
	walOffCRC       = 24
	walSyncInterval = time.Millisecond
)

// walFrame is one decoded log record.
type walFrame struct {
	id   uint64
	lsn  uint64
	data []byte
}

// encodeFrame builds a self-describing, checksummed WAL frame.
func encodeFrame(id, lsn uint64, data []byte) []byte {
	buf := make([]byte, walHeaderSize+len(data))
	putUint32(buf, walOffMagic, frameMagic)
	putUint64(buf, walOffID, id)
	putUint64(buf, walOffLSN, lsn)
	putUint32(buf, walOffLength, uint32(len(data)))
	crc := checksum(buf[:walOffCRC], data)
	putUint32(buf, walOffCRC, crc)
	copy(buf[walHeaderSize:], data)
	return buf
}

// walWriter appends frames and group-fsyncs them. Appenders block until the
// background syncer durable-publishes the generation their frame joined.
type walWriter struct {
	f           *os.File
	mu          sync.Mutex
	offset      int64
	generations map[uint64]chan error
	genNonce    uint64
	wake        chan struct{}
	stop        chan struct{}
	done        chan struct{}
}

func openWAL(dir string) (*walWriter, error) {
	path := filepath.Join(dir, WALFileName)
	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o600)
	if err != nil {
		return nil, err
	}
	info, err := f.Stat()
	if err != nil {
		_ = f.Close()
		return nil, err
	}
	w := &walWriter{
		f:           f,
		offset:      info.Size(),
		generations: make(map[uint64]chan error),
		wake:        make(chan struct{}, 1),
		stop:        make(chan struct{}),
		done:        make(chan struct{}),
	}
	go w.syncLoop()
	return w, nil
}

// commit appends one frame and waits until it is fsynced. Multiple commits
// landing between two sync ticks share a single fsync (group commit).
func (w *walWriter) commit(ctx context.Context, frame []byte) error {
	w.mu.Lock()
	if _, err := w.f.Write(frame); err != nil {
		w.mu.Unlock()
		return err
	}
	w.offset += int64(len(frame))
	w.genNonce++
	gen := w.genNonce
	ch := make(chan error, 1)
	w.generations[gen] = ch
	w.mu.Unlock()

	select {
	case w.wake <- struct{}{}:
	default:
	}

	select {
	case err := <-ch:
		return err
	case <-ctx.Done():
		return ctx.Err()
	case <-w.stop:
		return ErrClosed
	}
}

func (w *walWriter) syncLoop() {
	defer close(w.done)
	timer := time.NewTimer(walSyncInterval)
	defer timer.Stop()
	for {
		select {
		case <-w.stop:
			return
		case <-w.wake:
			w.syncGeneration()
			resetTimer(timer, walSyncInterval)
		case <-timer.C:
			w.syncGeneration()
			resetTimer(timer, walSyncInterval)
		}
	}
}

func resetTimer(t *time.Timer, d time.Duration) {
	if !t.Stop() {
		select {
		case <-t.C:
		default:
		}
	}
	t.Reset(d)
}

// syncGeneration fsyncs everything appended so far and wakes every waiter of
// every pending generation. Callers never hold a cache lock here.
func (w *walWriter) syncGeneration() {
	w.mu.Lock()
	if len(w.generations) == 0 {
		w.mu.Unlock()
		return
	}
	err := w.f.Sync()
	waiters := w.generations
	w.generations = make(map[uint64]chan error)
	w.mu.Unlock()

	for _, ch := range waiters {
		ch <- err
	}
}

// checkpoint truncates the WAL to zero length. It must be called only after
// every acknowledged frame has been reflected in a synced data file.
func (w *walWriter) checkpoint() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if err := w.f.Truncate(0); err != nil {
		return err
	}
	if _, err := w.f.Seek(0, io.SeekStart); err != nil {
		return err
	}
	w.offset = 0
	return w.f.Sync()
}

func (w *walWriter) close() {
	close(w.stop)
	<-w.done
}

// readWALFrames replays the log from the start and returns every valid
// frame up to the first torn or corrupt tail frame. The boolean reports
// whether a torn tail was observed (the log is a write-once stream, so the
// invalid prefix is the only corruption possible).
func readWALFrames(dir string, pageSize int) (frames []walFrame, torn bool, err error) {
	path := filepath.Join(dir, WALFileName)
	f, err := os.Open(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, false, nil
		}
		return nil, false, err
	}
	defer f.Close()

	info, err := f.Stat()
	if err != nil {
		return nil, false, err
	}
	raw := make([]byte, info.Size())
	if _, err := io.ReadFull(f, raw); err != nil && err != io.ErrUnexpectedEOF {
		return nil, false, err
	}

	off := 0
	for off+walHeaderSize <= len(raw) {
		hdr := raw[off : off+walHeaderSize]
		if uint32At(hdr, walOffMagic) != frameMagic {
			return frames, true, nil
		}
		payloadLen := int(uint32At(hdr, walOffLength))
		if payloadLen != pageSize || off+walHeaderSize+payloadLen > len(raw) {
			return frames, true, nil
		}
		id := uint64At(hdr, walOffID)
		lsn := uint64At(hdr, walOffLSN)
		payload := raw[off+walHeaderSize : off+walHeaderSize+payloadLen]
		if checksum(hdr[:walOffCRC], payload) != uint32At(hdr, walOffCRC) {
			return frames, true, nil
		}
		data := make([]byte, payloadLen)
		copy(data, payload)
		frames = append(frames, walFrame{id: id, lsn: lsn, data: data})
		off += walHeaderSize + payloadLen
	}
	if off != len(raw) {
		torn = true
	}
	return frames, torn, nil
}
