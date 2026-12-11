// Package progress provides a concurrency-safe, recoverable store for the
// union of completed half-open key intervals reported by batch workers.
//
// Each Report merges the supplied interval with the current sorted disjoint
// interval set under one state lock and writes a CRC-protected fixed-size WAL
// frame into a shared memory-mapped append log. On Open, the latest atomic
// snapshot and the contiguous valid WAL prefix are replayed; a torn or
// checksum-invalid tail is discarded and truncated.
//
// Call Sync or Close to msync/fsync WAL data to stable storage. A process
// killed with SIGKILL cannot lose a Report that returned successfully because
// its frame is already present in the shared kernel page cache.
package progress

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"time"
)

const walFileName = "progress.wal"

// Config controls optional persistence behavior. Most callers can use the
// zero value through Open without options.
type Config struct {
	// SnapshotEvery triggers an atomic snapshot and WAL compaction after
	// this many reported updates. Zero disables automatic snapshots; call
	// Snapshot explicitly when compaction is desired.
	SnapshotEvery uint64

	// SyncInterval periodically calls fsync on the WAL. Zero disables the
	// background syncer. Sync and Close always flush the WAL.
	SyncInterval time.Duration
}

// Option configures a Store.
type Option func(*Config)

// WithSnapshotEvery enables automatic snapshot/compaction after n updates.
func WithSnapshotEvery(n uint64) Option {
	return func(c *Config) { c.SnapshotEvery = n }
}

// WithPeriodicSync enables a background WAL fsync at the given interval.
func WithPeriodicSync(interval time.Duration) Option {
	return func(c *Config) {
		if interval > 0 {
			c.SyncInterval = interval
		}
	}
}

// Stats is a point-in-time copy of store counters and recovery metadata.
type Stats struct {
	Updates                uint64
	Sequence               uint64
	RangeCount             int
	CompletedKeys          int64
	WALBytes               int64
	PendingSnapshotRecords uint64
	LastSync               time.Time
	LastSnapshot           time.Time
	Recovery               RecoveryInfo
	SnapshotError          error
	SyncError              error
}

// Store is a persistent union of completed key intervals.
//
// A Store is safe for concurrent use by multiple goroutines.
type Store struct {
	dir string
	cfg Config

	mu       sync.Mutex
	wal      *walLog
	lock     *fileLock
	ranges   []Range
	seq      uint64
	updates  uint64
	walBytes int64

	pendingSnapshot uint64
	snapshotSeq     uint64
	lastSync        time.Time
	lastSnapshot    time.Time
	snapshotErr     error
	syncErr         error

	recovery RecoveryInfo
	closed   bool

	syncStop chan struct{}
	syncDone chan struct{}
}

// Open creates or reopens a progress store in dir. Directories are created as
// needed. The directory is locked with an advisory file lock so two processes
// cannot recover and append to the same WAL simultaneously.
func Open(dir string, opts ...Option) (*Store, error) {
	if dir == "" {
		dir = "."
	}
	cfg := Config{}
	for _, opt := range opts {
		opt(&cfg)
	}

	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, fmt.Errorf("create progress directory %q: %w", dir, err)
	}

	lock, err := acquireFileLock(dir)
	if err != nil {
		return nil, err
	}

	snapshotPath := filepath.Join(dir, snapshotFileName)
	snap, snapshotOK, err := loadSnapshot(snapshotPath)
	if err != nil {
		_ = lock.release()
		return nil, fmt.Errorf("load progress snapshot: %w", err)
	}

	walPath := filepath.Join(dir, walFileName)
	wal, walRanges, recovery, err := recoverWAL(walPath)
	if err != nil {
		_ = lock.release()
		return nil, err
	}
	walLog, err := newWALLog(wal, recovery.ValidBytes)
	if err != nil {
		_ = wal.Close()
		_ = lock.release()
		return nil, err
	}

	combined := make([]Range, 0, len(snap.ranges)+len(walRanges))
	combined = append(combined, snap.ranges...)
	combined = append(combined, walRanges...)
	ranges := NormalizeRanges(combined)

	seq := snap.seq
	if recovery.WALSequence > seq {
		seq = recovery.WALSequence
	}

	recovery.UsedSnapshot = snapshotOK
	recovery.SnapshotSequence = snap.seq

	s := &Store{
		dir:      dir,
		cfg:      cfg,
		wal:      walLog,
		lock:     lock,
		ranges:   ranges,
		seq:      seq,
		updates:  seq,
		walBytes: recovery.ValidBytes,
		recovery: recovery,
	}

	if cfg.SyncInterval > 0 {
		s.syncStop = make(chan struct{})
		s.syncDone = make(chan struct{})
		go s.syncLoop(cfg.SyncInterval)
	}
	return s, nil
}

// Report records that the half-open key interval [r.Start, r.End) completed.
// Overlapping, duplicate, and adjacent reports are folded into the global
// normalized interval set. Report is linearizable and safe for concurrent
// callers.
func (s *Store) Report(r Range) error {
	if !r.Valid() {
		return fmt.Errorf("%w: interval [%d,%d)", ErrInvalidRange, r.Start, r.End)
	}

	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return ErrClosed
	}

	seq := s.seq + 1
	if err := s.wal.append(seq, r); err != nil {
		return fmt.Errorf("append progress WAL: %w", err)
	}

	s.seq = seq
	s.walBytes += walFrameSize
	s.ranges = insertMerged(s.ranges, r)
	s.updates++
	s.pendingSnapshot++

	if s.cfg.SnapshotEvery > 0 && s.pendingSnapshot >= s.cfg.SnapshotEvery {
		if err := s.writeSnapshotLocked(); err != nil {
			s.snapshotErr = err
		}
	}
	return nil
}

// Add is a convenience wrapper for Report(Range{Start, End}).
func (s *Store) Add(start, end int64) error {
	return s.Report(Range{Start: start, End: end})
}

// AddRange is an explicit alias for Report.
func (s *Store) AddRange(r Range) error {
	return s.Report(r)
}

// Ranges returns a copy of the current sorted, disjoint, merged intervals.
func (s *Store) Ranges() []Range {
	s.mu.Lock()
	defer s.mu.Unlock()
	return append([]Range(nil), s.ranges...)
}

// CompletedRanges is an alias for Ranges.
func (s *Store) CompletedRanges() []Range {
	return s.Ranges()
}

// RangeCount returns the number of merged disjoint intervals.
func (s *Store) RangeCount() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	return len(s.ranges)
}

// CompletedKeys returns the number of distinct integer keys covered by the
// merged interval set. Overlapping reports count each key exactly once.
func (s *Store) CompletedKeys() int64 {
	s.mu.Lock()
	defer s.mu.Unlock()
	return totalLength(s.ranges)
}

// Contains reports whether key is part of the completed union.
func (s *Store) Contains(key int64) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	i := sort.Search(len(s.ranges), func(i int) bool {
		return s.ranges[i].Start > key
	})
	if i == 0 {
		return false
	}
	return s.ranges[i-1].End > key
}

// Stats returns a point-in-time copy of store metrics.
func (s *Store) Stats() Stats {
	s.mu.Lock()
	defer s.mu.Unlock()
	return Stats{
		Updates:                s.updates,
		Sequence:               s.seq,
		RangeCount:             len(s.ranges),
		CompletedKeys:          totalLength(s.ranges),
		WALBytes:               s.walBytes,
		PendingSnapshotRecords: s.pendingSnapshot,
		LastSync:               s.lastSync,
		LastSnapshot:           s.lastSnapshot,
		Recovery:               s.recovery,
		SnapshotError:          s.snapshotErr,
		SyncError:              s.syncErr,
	}
}

// Sync flushes the WAL to stable storage.
func (s *Store) Sync() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return ErrClosed
	}
	if err := s.wal.sync(); err != nil {
		s.syncErr = err
		return fmt.Errorf("sync progress WAL: %w", err)
	}
	s.lastSync = time.Now()
	s.syncErr = nil
	return nil
}

// Flush is an alias for Sync.
func (s *Store) Flush() error {
	return s.Sync()
}

// Snapshot writes an atomic full-state snapshot and compacts the WAL. It
// returns a copy of the merged ranges captured by the snapshot.
func (s *Store) Snapshot() ([]Range, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return nil, ErrClosed
	}
	if err := s.writeSnapshotLocked(); err != nil {
		s.snapshotErr = err
		return nil, err
	}
	return append([]Range(nil), s.ranges...), nil
}

func (s *Store) writeSnapshotLocked() error {
	if err := writeSnapshotAtomic(s.dir, s.seq, s.ranges); err != nil {
		return err
	}
	if err := s.wal.reset(); err != nil {
		return fmt.Errorf("compact WAL after snapshot: %w", err)
	}

	s.walBytes = 0
	s.pendingSnapshot = 0
	s.snapshotSeq = s.seq
	s.lastSnapshot = time.Now()
	return nil
}

func (s *Store) syncLoop(interval time.Duration) {
	defer close(s.syncDone)
	ticker := time.NewTicker(interval)
	defer ticker.Stop()

	for {
		select {
		case <-s.syncStop:
			return
		case <-ticker.C:
			if err := s.Sync(); err != nil && !errors.Is(err, ErrClosed) {
				s.mu.Lock()
				s.syncErr = err
				s.mu.Unlock()
			}
		}
	}
}

// Close flushes and closes the WAL and releases the directory lock. It is safe
// to call once; subsequent calls return ErrClosed.
func (s *Store) Close() error {
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return ErrClosed
	}
	s.closed = true
	stop := s.syncStop
	done := s.syncDone
	wal := s.wal
	lock := s.lock
	s.mu.Unlock()

	if stop != nil {
		close(stop)
		<-done
	}

	s.mu.Lock()
	defer s.mu.Unlock()

	var walCloseErr, lockErr error
	if wal != nil {
		walCloseErr = wal.close()
	}
	if lock != nil {
		lockErr = lock.release()
	}
	s.wal = nil
	s.lock = nil
	return errors.Join(walCloseErr, lockErr)
}
