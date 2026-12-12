package banfilter

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"os"
	"path/filepath"
	"sync"
	"time"
)

const (
	walName      = "wal.log"
	snapName     = "snapshot.bin"
	snapTempName = "snapshot.bin.tmp"

	magic0 byte = 0xBF
	magic1 byte = 0x10

	frameBan   byte = 1
	frameUnban byte = 2

	sizePrefix = 4
	headerLen  = 2 + 1 + 4 // magic + type + key length
	crcLen     = 4
	maxFrame   = maxKeyLen + 64
)

var castagnoli = crc32.MakeTable(crc32.Castagnoli)

// ErrCorrupt is returned when a committed frame fails verification. A
// torn (partial) final frame is not corruption: it is truncated away.
var ErrCorrupt = errors.New("banfilter: corrupt frame")

// errTornTail marks a partial or unverifiable final frame at EOF.
var errTornTail = errors.New("banfilter: torn frame at end of log")

type wal struct {
	dir    string
	cfg    options
	filter *Filter

	mu      sync.Mutex
	file    *os.File
	buf     []byte
	logical int64

	stop   chan struct{}
	done   chan struct{}
	notify chan struct{}

	closeOnce sync.Once
	writeErr  error
}

func openWAL(dir string, cfg options, f *Filter) (*wal, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}
	w := &wal{
		dir:    dir,
		cfg:    cfg,
		filter: f,
		buf:    make([]byte, 0, 4096),
		stop:   make(chan struct{}),
		done:   make(chan struct{}),
		notify: make(chan struct{}, 1),
	}

	// Load the snapshot first, then the WAL. Replay happens before any
	// caller can touch the filter, so no shard locking is required, but
	// the same apply routine is reused.
	if err := w.loadSnapshot(); err != nil {
		return nil, err
	}

	path := filepath.Join(dir, walName)
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return nil, err
	}
	valid, err := replayStream(file, f.applyReplay)
	if err != nil && !errors.Is(err, errTornTail) {
		file.Close()
		return nil, err
	}
	// Drop any torn tail so future appends never follow garbage bytes.
	if err := file.Truncate(valid); err != nil {
		file.Close()
		return nil, err
	}
	info, err := file.Stat()
	if err != nil {
		file.Close()
		return nil, err
	}
	w.file = file
	w.logical = info.Size()

	go w.flushLoop()
	return w, nil
}

// appendChange appends one transition to the WAL and updates the
// in-memory map in the same critical section. The lock order is always
// wal.mu then shard.mu, both here and in compaction, so no deadlock is
// possible and the on-disk order matches the in-memory order exactly.
func (w *wal) appendChange(key string, untilNanos int64, isUnban bool) error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.writeErr != nil {
		return w.writeErr
	}

	s := w.filter.shardFor(key)
	s.mu.Lock()
	if isUnban {
		if _, ok := s.m[key]; !ok {
			s.mu.Unlock()
			return nil // nothing to release; no tombstone needed
		}
		delete(s.m, key)
	} else {
		s.m[key] = entry{until: untilNanos}
	}
	s.mu.Unlock()

	frameType := frameBan
	if isUnban {
		frameType = frameUnban
	}
	if err := w.encodeFrame(key, untilNanos, frameType); err != nil {
		return err
	}

	if w.cfg.syncAlways {
		return w.flushLocked(true)
	}
	if len(w.buf) >= w.cfg.bufferLimit {
		if err := w.flushLocked(false); err != nil {
			return err
		}
		select {
		case w.notify <- struct{}{}:
		default:
		}
	}
	return nil
}

// encodeFrame builds one frame into the buffer:
//
//	[4-byte frame length][magic 2][type 1][klen 4][payload][crc32c 4]
//
// For a ban, payload is an 8-byte unban timestamp followed by the key;
// for an unban it is just the key.
func (w *wal) encodeFrame(key string, untilNanos int64, frameType byte) error {
	payloadLen := len(key)
	if frameType == frameBan {
		payloadLen += 8
	}
	frameLen := headerLen + payloadLen + crcLen
	if frameLen > maxFrame {
		return errors.New("banfilter: frame too large")
	}

	start := len(w.buf)
	w.buf = append(w.buf, 0, 0, 0, 0)
	frameStart := len(w.buf)
	w.buf = append(w.buf, magic0, magic1, frameType)
	w.buf = binary.LittleEndian.AppendUint32(w.buf, uint32(len(key)))
	if frameType == frameBan {
		w.buf = binary.LittleEndian.AppendUint64(w.buf, uint64(untilNanos))
	}
	w.buf = append(w.buf, key...)

	sum := crc32.Checksum(w.buf[frameStart:], castagnoli)
	w.buf = binary.LittleEndian.AppendUint32(w.buf, sum)
	binary.LittleEndian.PutUint32(w.buf[start:], uint32(frameLen))

	w.logical += int64(sizePrefix + frameLen)
	return nil
}

func (w *wal) flushLocked(fsync bool) error {
	if len(w.buf) == 0 {
		return nil
	}
	if _, err := w.file.Write(w.buf); err != nil {
		w.writeErr = err
		return err
	}
	if fsync && w.cfg.fsync {
		if err := w.file.Sync(); err != nil {
			w.writeErr = err
			return err
		}
	}
	w.buf = w.buf[:0]
	return nil
}

func (w *wal) flushLoop() {
	defer close(w.done)
	interval := w.cfg.syncInterval
	if interval <= 0 {
		interval = 10 * time.Millisecond
	}
	ticker := time.NewTicker(interval)
	defer ticker.Stop()
	for {
		select {
		case <-w.stop:
			return
		case <-ticker.C:
		case <-w.notify:
		}
		w.mu.Lock()
		if w.isStopping() {
			w.mu.Unlock()
			return
		}
		err := w.flushLocked(w.cfg.fsync)
		if err == nil && w.cfg.compactAt > 0 && w.logical >= w.cfg.compactAt {
			err = w.compactLocked()
		}
		w.mu.Unlock()
		if err != nil {
			// Record the fault so subsequent caller-visible writes fail
			// fast instead of silently buffering onto a dead log.
			w.mu.Lock()
			w.writeErr = err
			w.mu.Unlock()
			return
		}
	}
}

func (w *wal) isStopping() bool {
	select {
	case <-w.stop:
		return true
	default:
		return false
	}
}

// sync forces a buffered flush and fsync.
func (w *wal) sync() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.flushLocked(true)
}

func (w *wal) compact() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if err := w.flushLocked(false); err != nil {
		return err
	}
	return w.compactLocked()
}

// compactLocked snapshots every active entry, atomically installs the
// snapshot, then truncates the WAL. Callers must hold w.mu.
//
// Crash windows are all safe:
//   - crash while writing the temp snapshot: snapshot.bin is untouched,
//     the full WAL still exists;
//   - crash after rename but before truncate: replay loads the snapshot
//     and then the still-complete WAL, which applies idempotently;
//   - crash after truncate: the snapshot alone reconstructs the state.
func (w *wal) compactLocked() error {
	f := w.filter
	nowNanos := f.now().UnixNano()
	if w.writeErr != nil {
		return w.writeErr
	}

	tmpPath := filepath.Join(w.dir, snapTempName)
	tmp, err := os.OpenFile(tmpPath, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}

	enc := newFrameEncoder(tmp)
	for _, s := range f.shards {
		s.mu.RLock()
		for k, e := range s.m {
			if !e.active(nowNanos) {
				continue
			}
			if err := enc.ban(k, e.until); err != nil {
				s.mu.RUnlock()
				tmp.Close()
				os.Remove(tmpPath)
				return err
			}
		}
		s.mu.RUnlock()
	}
	if err := enc.finish(); err != nil {
		tmp.Close()
		os.Remove(tmpPath)
		return err
	}
	if w.cfg.fsync {
		if err := tmp.Sync(); err != nil {
			tmp.Close()
			os.Remove(tmpPath)
			return err
		}
	}
	if err := tmp.Close(); err != nil {
		return err
	}

	snapPath := filepath.Join(w.dir, snapName)
	if err := os.Rename(tmpPath, snapPath); err != nil {
		os.Remove(tmpPath)
		return err
	}
	if err := fsyncDir(w.dir); err != nil {
		return err
	}

	// The snapshot is now durable and visible. Persist that fact in the
	// WAL's own file metadata before discarding any log bytes, so a crash
	// never leaves an orphaned truncation without a reachable snapshot.
	if w.cfg.fsync {
		if err := w.file.Sync(); err != nil {
			return err
		}
	}
	if err := w.file.Truncate(0); err != nil {
		return err
	}
	w.logical = 0
	if w.cfg.fsync {
		if err := w.file.Sync(); err != nil {
			return err
		}
		if err := fsyncDir(w.dir); err != nil {
			return err
		}
	}
	return nil
}

func (w *wal) close() error {
	var err error
	w.closeOnce.Do(func() {
		close(w.stop)
		<-w.done
		w.mu.Lock()
		err = w.flushLocked(true)
		if cerr := w.file.Close(); err == nil {
			err = cerr
		}
		w.mu.Unlock()
	})
	return err
}

func (w *wal) size() int64 {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.logical + int64(len(w.buf))
}

func (w *wal) snapshotSize() int64 {
	info, err := os.Stat(filepath.Join(w.dir, snapName))
	if err != nil {
		return 0
	}
	return info.Size()
}

func (w *wal) loadSnapshot() error {
	path := filepath.Join(w.dir, snapName)
	file, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	defer file.Close()
	if _, err := replayStream(file, w.filter.applyReplay); err != nil &&
		!errors.Is(err, errTornTail) {
		return err
	}
	return nil
}

// applyReplay is the single mutation routine used while loading both
// snapshots and WAL frames. Expired bans and bans superseded by a later
// unban never enter the map.
func (f *Filter) applyReplay(frameType byte, key string, untilNanos int64) {
	nowNanos := f.now().UnixNano()
	s := f.shardFor(key)
	s.mu.Lock()
	defer s.mu.Unlock()
	switch frameType {
	case frameBan:
		if untilNanos != 0 && untilNanos <= nowNanos {
			return
		}
		s.m[key] = entry{until: untilNanos}
	case frameUnban:
		delete(s.m, key)
	}
}

func fsyncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	err = d.Sync()
	if cerr := d.Close(); err == nil {
		err = cerr
	}
	return err
}

// frameEncoder streams frames into a file, reusing one scratch slice per
// compaction so each emitted frame allocates nothing.
type frameEncoder struct {
	file *os.File
	buf  []byte
}

func newFrameEncoder(file *os.File) *frameEncoder {
	return &frameEncoder{file: file, buf: make([]byte, 0, 256)}
}

func (e *frameEncoder) ban(key string, untilNanos int64) error {
	e.buf = e.buf[:0]
	frameLen := headerLen + 8 + len(key) + crcLen
	e.buf = binary.LittleEndian.AppendUint32(e.buf, uint32(frameLen))
	frameStart := len(e.buf)
	e.buf = append(e.buf, magic0, magic1, frameBan)
	e.buf = binary.LittleEndian.AppendUint32(e.buf, uint32(len(key)))
	e.buf = binary.LittleEndian.AppendUint64(e.buf, uint64(untilNanos))
	e.buf = append(e.buf, key...)
	sum := crc32.Checksum(e.buf[frameStart:], castagnoli)
	e.buf = binary.LittleEndian.AppendUint32(e.buf, sum)
	_, err := e.file.Write(e.buf)
	return err
}

// finish flushes the file's kernel buffers after all frames are written.
func (e *frameEncoder) finish() error { return e.file.Sync() }
