package prefixrt

import (
	"bufio"
	"errors"
	"io"
	"os"
	"path/filepath"
	"sync"
)

// SyncMode controls the durability/latency trade-off for the write-ahead log.
type SyncMode uint8

const (
	// SyncAlways fsyncs after every mutation. A completed call guarantees the
	// change survives a power loss, at the cost of one flush per commit.
	SyncAlways SyncMode = iota
	// SyncInterval groups commits and flushes at most every SyncInterval
	// (configured via Option), giving high update throughput with bounded
	// exposure to recent in-memory writes.
	SyncInterval
	// SyncDisabled writes to the OS page cache only. It is the fastest mode
	// and still guarantees consistency (never corruption); only the most
	// recent unsynced tail may be lost on an OS/host crash.
	SyncDisabled
)

const (
	walName        = "wal.log"
	snapName       = "snapshot.idx"
	backupName     = "snapshot.prev"
	tmpSuffix      = ".tmp"
	maxRecordSize  = 1 << 28
	maxOpsPerBatch = 1 << 24
)

type wal struct {
	mu     sync.Mutex
	dir    string
	path   string
	f      *os.File
	bw     *bufio.Writer
	mode   SyncMode
	dirty  bool
	closed bool
}

func openWAL(dir string, mode SyncMode) (*wal, error) {
	path := filepath.Join(dir, walName)
	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, err
	}
	if _, err := f.Seek(0, io.SeekEnd); err != nil {
		f.Close()
		return nil, err
	}
	w := &wal{dir: dir, path: path, f: f, mode: mode,
		bw: bufio.NewWriterSize(f, 1<<16)}
	return w, nil
}

// append records one entry under w.mu. In SyncAlways the bytes are flushed and
// fsynced before returning; otherwise they sit in the buffer until flush.
func (w *wal) append(recType byte, payload []byte) error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.closed {
		return ErrClosed
	}
	if err := writeRecord(w.bw, recType, payload); err != nil {
		return err
	}
	w.dirty = true
	if w.mode == SyncAlways {
		return w.flushLocked()
	}
	return nil
}

func (w *wal) flushLocked() error {
	if err := w.bw.Flush(); err != nil {
		return err
	}
	if err := w.f.Sync(); err != nil {
		return err
	}
	w.dirty = false
	return nil
}

// Flush durably commits every buffered record.
func (w *wal) Flush() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.closed {
		return ErrClosed
	}
	return w.flushLocked()
}

// rotate starts a fresh log after a snapshot has been durably installed.
func (w *wal) rotate() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if err := w.flushLocked(); err != nil {
		return err
	}
	if err := w.f.Close(); err != nil {
		return err
	}
	if err := os.Remove(w.path); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	f, err := os.OpenFile(w.path, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	w.f = f
	w.bw.Reset(f)
	w.dirty = false
	return nil
}

func (w *wal) close() error {
	w.mu.Lock()
	defer w.mu.Unlock()
	if w.closed {
		return nil
	}
	w.closed = true
	if err := w.bw.Flush(); err != nil {
		w.f.Close()
		return err
	}
	return w.f.Close()
}

// replayEntry is one decoded WAL record handed to the recovery loop.
type replayEntry struct {
	recType byte
	payload []byte
}

// readWAL replays records from the log. A torn or checksum-bad tail is treated
// as end-of-log: those bytes were never committed and repair truncates them.
func readWAL(path string) (entries []replayEntry, validBytes int64, err error) {
	f, err := os.Open(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil, 0, nil
		}
		return nil, 0, err
	}
	defer f.Close()

	cr := &countingReader{r: f}
	for {
		start := cr.n
		recType, payload, _, rerr := readRecordBytes(cr)
		if rerr == io.EOF || errors.Is(rerr, errCorrupt) {
			// A torn or checksum-bad tail was never committed; stop at the
			// last fully verified record boundary.
			return entries, start, nil
		}
		if rerr != nil {
			return nil, 0, rerr
		}
		entries = append(entries, replayEntry{recType: recType, payload: payload})
	}
}

type countingReader struct {
	r io.Reader
	n int64
}

func (c *countingReader) Read(p []byte) (int, error) {
	n, err := c.r.Read(p)
	c.n += int64(n)
	return n, err
}

// repairWAL truncates any uncommitted tail so the on-disk log is exactly the
// records that were durably committed.
func repairWAL(path string, validBytes int64) error {
	info, err := os.Stat(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	if info.Size() == validBytes {
		return nil
	}
	return os.Truncate(path, validBytes)
}
