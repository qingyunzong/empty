package intervalstats

import (
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"time"
)

const (
	walName          = "wal.log"
	defaultWALBuffer = 1 << 18
)

// Options configures a Store. The zero value is valid.
type Options struct {
	// SyncWrites flushes and fsyncs the WAL on every Add. It gives the
	// strongest durability (an acknowledged Add survives a power loss) at
	// a large throughput cost. When false, acknowledged Adds survive a
	// process crash only after a flush (see FlushInterval, Sync, Close);
	// recovery always yields a consistent prefix of the version history.
	SyncWrites bool
	// FlushInterval enables a background goroutine that flushes and
	// fsyncs the WAL at the given interval. Zero disables it.
	FlushInterval time.Duration
	// WALBufferSize is the in-memory WAL write buffer. Defaults to 256KiB.
	WALBufferSize int
}

// Store is a persistent, MVCC-style ordered key space with interval sums.
// All methods are safe for concurrent use.
type Store struct {
	mu          sync.RWMutex
	dir         string
	syncWrites  bool
	ix          orderedIndex
	version     uint64 // latest committed version; 0 means empty
	prunedBelow uint64 // versions < prunedBelow are discarded
	wal         *walWriter
	walBufSize  int
	closed      bool

	flusherOn   bool
	stopCh      chan struct{}
	flusherDone chan struct{}
	flushEvery  time.Duration
}

// Open opens or creates a store in dir, replaying the snapshot (if any) and
// the WAL. A torn or corrupt WAL tail is truncated so recovery always
// yields a consistent prefix of the version history.
func Open(dir string, opts *Options) (*Store, error) {
	o := Options{WALBufferSize: defaultWALBuffer}
	if opts != nil {
		o = *opts
		if o.WALBufferSize <= 0 {
			o.WALBufferSize = defaultWALBuffer
		}
	}
	if err := os.MkdirAll(dir, 0o777); err != nil {
		return nil, err
	}
	s := &Store{
		dir:         dir,
		syncWrites:  o.SyncWrites,
		walBufSize:  o.WALBufferSize,
		flushEvery:  o.FlushInterval,
		stopCh:      make(chan struct{}),
		flusherDone: make(chan struct{}),
	}
	// Remove any leftover incomplete snapshot attempt.
	os.Remove(filepath.Join(dir, snapshotTmp))
	snapPath := filepath.Join(dir, snapshotName)
	if _, err := os.Stat(snapPath); err == nil {
		ix, ver, pruned, err := loadSnapshot(snapPath)
		if err != nil {
			return nil, fmt.Errorf("load snapshot: %w", err)
		}
		s.ix, s.version, s.prunedBelow = ix, ver, pruned
	}
	walPath := filepath.Join(dir, walName)
	f, err := os.OpenFile(walPath, os.O_CREATE|os.O_RDWR, 0o666)
	if err != nil {
		return nil, err
	}
	off, err := recoverWAL(f, s.applyRecord)
	if err != nil {
		f.Close()
		return nil, fmt.Errorf("recover wal: %w", err)
	}
	if err := f.Truncate(off); err != nil {
		f.Close()
		return nil, err
	}
	if _, err := f.Seek(off, 0); err != nil {
		f.Close()
		return nil, err
	}
	s.wal = newWALWriter(f, o.WALBufferSize)
	if o.FlushInterval > 0 {
		s.flusherOn = true
		go s.flushLoop()
	} else {
		close(s.flusherDone)
	}
	return s, nil
}

// applyRecord replays one WAL record during recovery. Records already
// covered by the snapshot (version <= s.version) are skipped, which makes
// replay idempotent across a crash between snapshot rename and WAL reset.
func (s *Store) applyRecord(payload []byte) {
	switch payload[0] {
	case recAdd:
		if len(payload) < 19 {
			return
		}
		version := binary.LittleEndian.Uint64(payload[1:9])
		klen := int(binary.LittleEndian.Uint16(payload[9:11]))
		if len(payload) != 19+klen {
			return
		}
		if version <= s.version {
			return
		}
		key := string(payload[11 : 11+klen])
		delta := int64(binary.LittleEndian.Uint64(payload[11+klen:]))
		e := s.ix.getOrInsert(key)
		var last int64
		if n := len(e.hist); n > 0 {
			last = e.hist[n-1].value
		}
		e.hist = append(e.hist, versionedValue{version: version, value: last + delta})
		s.version = version
	case recPrune:
		if len(payload) < 9 {
			return
		}
		p := binary.LittleEndian.Uint64(payload[1:9])
		if p > s.prunedBelow {
			s.ix.pruneAll(p)
			s.prunedBelow = p
		}
	}
}

// Add applies delta to key and commits it as a new version, which it
// returns. Versions start at 1 and increase by one per Add.
func (s *Store) Add(key string, delta int64) (uint64, error) {
	if len(key) > 0xffff {
		return 0, ErrKeyTooLarge
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return 0, ErrClosed
	}
	v := s.version + 1
	if err := s.wal.appendAdd(v, key, delta); err != nil {
		return 0, err
	}
	e := s.ix.getOrInsert(key)
	var last int64
	if n := len(e.hist); n > 0 {
		last = e.hist[n-1].value
	}
	e.hist = append(e.hist, versionedValue{version: v, value: last + delta})
	s.version = v
	if s.syncWrites {
		if err := s.wal.sync(); err != nil {
			return 0, err
		}
	}
	return v, nil
}

// Version returns the latest committed version.
func (s *Store) Version() uint64 {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.version
}

// PrunedBelow returns the prune horizon: versions strictly below it have
// been discarded and can no longer be queried.
func (s *Store) PrunedBelow() uint64 {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.prunedBelow
}

// RangeSum returns the exact sum of all keys in [lo, hi) as of version.
// An empty hi means no upper bound. It returns ErrVersionPruned for
// versions below the prune horizon and ErrVersionFuture for versions newer
// than the latest committed version.
func (s *Store) RangeSum(version uint64, lo, hi string) (int64, error) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if s.closed {
		return 0, ErrClosed
	}
	if err := s.checkVersion(version); err != nil {
		return 0, err
	}
	hasHi := hi != ""
	if hasHi && hi <= lo {
		return 0, nil
	}
	return s.ix.rangeSum(version, lo, hi, hasHi), nil
}

// Get returns the cumulative value of key as of version.
func (s *Store) Get(key string, version uint64) (int64, error) {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if s.closed {
		return 0, ErrClosed
	}
	if err := s.checkVersion(version); err != nil {
		return 0, err
	}
	e := s.ix.get(key)
	if e == nil {
		return 0, nil
	}
	return e.valueAt(version), nil
}

func (s *Store) checkVersion(version uint64) error {
	if version > s.version {
		return fmt.Errorf("%w (version %d, latest %d)", ErrVersionFuture, version, s.version)
	}
	if version < s.prunedBelow {
		return fmt.Errorf("%w (version %d, horizon %d)", ErrVersionPruned, version, s.prunedBelow)
	}
	return nil
}

// Prune discards all history for versions strictly below minVersion.
// Queries at versions >= minVersion remain exact; queries below it return
// ErrVersionPruned, including after a restart. Prune is durable: it is
// recorded in the WAL and included in snapshots.
func (s *Store) Prune(minVersion uint64) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return ErrClosed
	}
	if minVersion > s.version {
		return fmt.Errorf("%w (version %d, latest %d)", ErrInvalidPrune, minVersion, s.version)
	}
	if minVersion <= s.prunedBelow {
		return nil
	}
	if err := s.wal.appendPrune(minVersion); err != nil {
		return err
	}
	if s.syncWrites {
		if err := s.wal.sync(); err != nil {
			return err
		}
	}
	s.ix.pruneAll(minVersion)
	s.prunedBelow = minVersion
	return nil
}

// Sync flushes the WAL to the OS and fsyncs it, making all previously
// acknowledged operations durable against power loss.
func (s *Store) Sync() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return ErrClosed
	}
	return s.wal.sync()
}

// Compact writes a snapshot of the current live state (including all
// history at or above the prune horizon) and resets the WAL, bounding its
// growth. It is safe to call concurrently with other operations.
func (s *Store) Compact() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return ErrClosed
	}
	if err := s.wal.sync(); err != nil {
		return err
	}
	if err := s.writeSnapshotLocked(); err != nil {
		return err
	}
	// Reset the WAL; the snapshot now covers everything up to s.version.
	if err := s.wal.f.Close(); err != nil {
		return err
	}
	walPath := filepath.Join(s.dir, walName)
	f, err := os.OpenFile(walPath, os.O_CREATE|os.O_RDWR|os.O_TRUNC, 0o666)
	if err != nil {
		return err
	}
	if _, err := f.Write([]byte(walMagic)); err != nil {
		f.Close()
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		return err
	}
	s.wal = newWALWriter(f, s.walBufSize)
	syncDir(s.dir)
	return nil
}

// Close flushes and fsyncs the WAL and releases resources. The store must
// not be used afterwards.
func (s *Store) Close() error {
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return nil
	}
	s.closed = true
	if s.flusherOn {
		close(s.stopCh)
	}
	s.mu.Unlock()
	<-s.flusherDone
	s.mu.Lock()
	defer s.mu.Unlock()
	var err error
	if s.wal != nil {
		if ferr := s.wal.sync(); ferr != nil {
			err = ferr
		}
		if cerr := s.wal.f.Close(); cerr != nil && err == nil {
			err = cerr
		}
		s.wal = nil
	}
	syncDir(s.dir)
	return err
}

func (s *Store) flushLoop() {
	defer close(s.flusherDone)
	t := time.NewTicker(s.flushEvery)
	defer t.Stop()
	for {
		select {
		case <-s.stopCh:
			return
		case <-t.C:
			s.mu.Lock()
			if !s.closed && s.wal != nil {
				s.wal.sync()
			}
			s.mu.Unlock()
		}
	}
}
