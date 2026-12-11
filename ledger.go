package dedup

import (
	"errors"
	"fmt"
	"hash/maphash"
	"math"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"time"
)

const (
	walFileName     = "ledger.wal"
	walPrevFileName = "ledger.wal.prev"
	walNewFileName  = "ledger.wal.new"
	lockFileName    = "ledger.lock"
	maxNoExpiration = int64(math.MaxInt64)
)

// RecoveryInfo describes what was read while opening the ledger.
type RecoveryInfo struct {
	SnapshotSequence   uint64
	SnapshotEntries    int
	ReplayedRecords    uint64
	TruncatedTailBytes int64
}

// Stats is a point-in-time view of the ledger.
type Stats struct {
	Keys           int
	WALBytes       int64
	LastSequence   uint64
	PendingBytes   int
	Accepted       uint64
	Duplicates     uint64
	Deleted        uint64
	Swept          uint64
	Recovery       RecoveryInfo
	MaintenanceErr string
}

type counters struct {
	accepted   atomic.Uint64
	duplicates atomic.Uint64
	deleted    atomic.Uint64
	swept      atomic.Uint64
}

// Ledger is a concurrent, crash-safe de-duplication index.
type Ledger struct {
	dir    string
	opt    Options
	seed   maphash.Seed
	shards []shard
	lock   *dirLock

	opMu      sync.RWMutex
	closed    atomic.Bool
	wal       *wal
	compactMu sync.Mutex
	counts    counters

	recovery RecoveryInfo

	bgStop chan struct{}
	bgDone chan struct{}

	maintMu  sync.Mutex
	maintErr error

	closeOnce sync.Once
	closeErr  error
}

// Open opens (or creates) a ledger rooted at dir. The directory is locked
// exclusively for the life of the Ledger.
func Open(dir string, opts ...Option) (*Ledger, error) {
	cfg := DefaultOptions()
	for _, opt := range opts {
		if opt == nil {
			continue
		}
		if err := opt(&cfg); err != nil {
			return nil, err
		}
	}
	return OpenWithOptions(dir, cfg)
}

// New is an alias for Open.
func New(dir string, opts ...Option) (*Ledger, error) { return Open(dir, opts...) }

// OpenWithOptions opens a ledger with an already-built Options value.
func OpenWithOptions(dir string, cfg Options) (*Ledger, error) {
	if err := validateOptions(&cfg); err != nil {
		return nil, err
	}
	if err := os.MkdirAll(dir, cfg.DirMode); err != nil {
		return nil, fmt.Errorf("dedup: create ledger directory: %w", err)
	}
	info, err := os.Stat(dir)
	if err != nil {
		return nil, fmt.Errorf("dedup: stat ledger directory: %w", err)
	}
	if !info.IsDir() {
		return nil, fmt.Errorf("dedup: %q is not a directory", dir)
	}

	lock, err := acquireDirLock(filepath.Join(dir, lockFileName))
	if err != nil {
		return nil, err
	}
	ok := false
	defer func() {
		if !ok {
			lock.Close()
		}
	}()

	_ = os.Remove(snapshotTempPath(dir))

	snap, _, snapErr := loadBestSnapshot(dir)
	if snapErr != nil {
		// A corrupt snapshot can still be reconstructed when the retained WAL
		// chain starts at sequence zero. Keep the error until completeness has
		// been checked below.
		snap = &snapshotData{}
	}

	nshards := roundUpPowerOfTwo(cfg.Shards)
	perShard := cfg.InitialCapacity
	if perShard > 0 {
		perShard = (perShard + nshards - 1) / nshards
	}
	if perShard < 1 {
		perShard = 1
	}
	l := &Ledger{
		dir:    dir,
		opt:    cfg,
		seed:   maphash.MakeSeed(),
		shards: make([]shard, nshards),
		lock:   lock,
	}
	for i := range l.shards {
		l.shards[i] = newShard(perShard)
	}
	for _, e := range snap.entries {
		l.shards[l.shardIndex(e.key)].put(e.key, e.expiresAt)
	}

	snapSeq := snap.seq
	apply := func(rec walRecord) error {
		if rec.seq <= snapSeq {
			return nil
		}
		if rec.op == opDelete {
			l.shards[l.shardIndex(rec.key)].remove(rec.key)
		} else {
			l.shards[l.shardIndex(rec.key)].put(rec.key, rec.expiresAt)
		}
		return nil
	}

	primary := filepath.Join(dir, walFileName)
	prevWAL := filepath.Join(dir, walPrevFileName)
	primaryBase, primaryExists, baseErr := readWALBase(primary)
	if baseErr != nil {
		return nil, baseErr
	}

	var prevRecovery walRecovery
	needPrev := false
	prevExists := false
	if exists, err := fileExists(prevWAL); err != nil {
		return nil, err
	} else {
		prevExists = exists
	}
	if primaryExists {
		needPrev = primaryBase > snapSeq
	} else {
		needPrev = prevExists
	}
	if needPrev {
		prevRecovery, err = scanWALFile(prevWAL, cfg.MaxRecordBytes, apply)
		if err != nil && !errors.Is(err, os.ErrNotExist) {
			return nil, err
		}
	}
	if primaryExists && primaryBase > snapSeq {
		if prevRecovery.lastSeq+1 < primaryBase {
			return nil, fmt.Errorf("%w: WAL starts at %d but history reaches %d", ErrIncompleteHistory, primaryBase, prevRecovery.lastSeq)
		}
	}
	if snapErr != nil {
		fullHistory := false
		switch {
		case primaryExists && primaryBase == 0:
			fullHistory = true
		case primaryExists && prevExists && prevRecovery.baseSeq == 0 && prevRecovery.lastSeq+1 >= primaryBase:
			fullHistory = true
		case !primaryExists && prevExists && prevRecovery.baseSeq == 0:
			fullHistory = true
		}
		if !fullHistory {
			return nil, errors.Join(snapErr, ErrIncompleteHistory)
		}
	}

	baseForNew := snapSeq
	if prevRecovery.lastSeq > baseForNew {
		baseForNew = prevRecovery.lastSeq
	}
	w, rec, err := openWAL(primary, baseForNew, cfg, apply)
	if err != nil {
		return nil, err
	}
	l.wal = w
	l.recovery = RecoveryInfo{
		SnapshotSequence:   snapSeq,
		SnapshotEntries:    len(snap.entries),
		ReplayedRecords:    prevRecovery.replayed + rec.replayed,
		TruncatedTailBytes: prevRecovery.truncatedBytes + rec.truncatedBytes,
	}

	if cfg.SweepInterval > 0 {
		l.bgStop = make(chan struct{})
		l.bgDone = make(chan struct{})
		go l.maintain()
	}
	ok = true
	return l, nil
}

func roundUpPowerOfTwo(n int) int {
	if n <= 1 {
		return 1
	}
	p := 1
	for p < n {
		p <<= 1
	}
	return p
}

func (l *Ledger) shardIndex(key string) int {
	return int(maphash.String(l.seed, key) & uint64(len(l.shards)-1))
}

func deadlineNanos(t time.Time) int64 {
	if t.IsZero() {
		return maxNoExpiration
	}
	const maxSec = int64(math.MaxInt64) / int64(time.Second)
	if t.Unix() > maxSec {
		return maxNoExpiration
	}
	return t.UnixNano()
}

func (l *Ledger) now() time.Time {
	return l.opt.Clock()
}

// Allow atomically checks key and records it when absent or expired.
//
// It returns accepted=true exactly once for a key inside one expiration
// window. accepted=false means a live entry already exists. A zero
// expiresAt means the key never expires.
func (l *Ledger) Allow(key string, expiresAt time.Time) (bool, error) {
	return l.AllowAt(key, expiresAt, l.now())
}

// Add is an alias for Allow.
func (l *Ledger) Add(key string, expiresAt time.Time) (bool, error) {
	return l.Allow(key, expiresAt)
}

// AllowAt is Allow with an explicit current time.
func (l *Ledger) AllowAt(key string, expiresAt time.Time, now time.Time) (bool, error) {
	l.opMu.RLock()
	defer l.opMu.RUnlock()
	if l.closed.Load() {
		return false, ErrClosed
	}

	exp := deadlineNanos(expiresAt)
	nowNs := now.UnixNano()
	s := &l.shards[l.shardIndex(key)]
	s.mu.Lock()
	defer s.mu.Unlock()

	if e, ok := s.entries[key]; ok {
		if e.expiresAt > nowNs {
			l.counts.duplicates.Add(1)
			return false, nil
		}
		if _, err := l.wal.append(opPut, key, exp); err != nil {
			return false, err
		}
		s.update(e, exp)
		l.counts.accepted.Add(1)
		return true, nil
	}
	if _, err := l.wal.append(opPut, key, exp); err != nil {
		return false, err
	}
	s.insert(key, exp)
	l.counts.accepted.Add(1)
	return true, nil
}

// Record is an alias for Allow.
func (l *Ledger) Record(key string, expiresAt time.Time) (bool, error) {
	return l.Allow(key, expiresAt)
}

// Seen reports whether key exists and is unexpired at the current time.
func (l *Ledger) Seen(key string) bool {
	return l.SeenAt(key, l.now())
}

// SeenAt reports whether key exists and is unexpired at now.
func (l *Ledger) SeenAt(key string, now time.Time) bool {
	l.opMu.RLock()
	defer l.opMu.RUnlock()
	if l.closed.Load() {
		return false
	}
	nowNs := now.UnixNano()
	s := &l.shards[l.shardIndex(key)]
	s.mu.Lock()
	defer s.mu.Unlock()
	e, ok := s.entries[key]
	return ok && e.expiresAt > nowNs
}

// IsDuplicate is the error-returning form of Seen.
func (l *Ledger) IsDuplicate(key string) (bool, error) {
	l.opMu.RLock()
	defer l.opMu.RUnlock()
	if l.closed.Load() {
		return false, ErrClosed
	}
	nowNs := l.now().UnixNano()
	s := &l.shards[l.shardIndex(key)]
	s.mu.Lock()
	defer s.mu.Unlock()
	e, ok := s.entries[key]
	return ok && e.expiresAt > nowNs, nil
}

// Check reports whether key is a duplicate. It is an alias for IsDuplicate.
func (l *Ledger) Check(key string) (bool, error) { return l.IsDuplicate(key) }

// Renew extends a live key's expiration. It never shortens an expiration and
// returns false if the key is absent or already expired.
func (l *Ledger) Renew(key string, expiresAt time.Time) (bool, error) {
	l.opMu.RLock()
	defer l.opMu.RUnlock()
	if l.closed.Load() {
		return false, ErrClosed
	}
	exp := deadlineNanos(expiresAt)
	nowNs := l.now().UnixNano()
	s := &l.shards[l.shardIndex(key)]
	s.mu.Lock()
	defer s.mu.Unlock()
	e, ok := s.entries[key]
	if !ok || e.expiresAt <= nowNs {
		return false, nil
	}
	if exp <= e.expiresAt {
		return true, nil
	}
	if _, err := l.wal.append(opPut, key, exp); err != nil {
		return false, err
	}
	s.update(e, exp)
	return true, nil
}

// Delete removes key and durably records a tombstone. It returns true when a
// resident entry was removed.
func (l *Ledger) Delete(key string) (bool, error) {
	l.opMu.RLock()
	defer l.opMu.RUnlock()
	if l.closed.Load() {
		return false, ErrClosed
	}
	s := &l.shards[l.shardIndex(key)]
	s.mu.Lock()
	defer s.mu.Unlock()
	e, ok := s.entries[key]
	if !ok {
		return false, nil
	}
	if _, err := l.wal.append(opDelete, key, 0); err != nil {
		return false, err
	}
	s.removeEntry(e)
	l.counts.deleted.Add(1)
	return true, nil
}

// Remove is an alias for Delete.
func (l *Ledger) Remove(key string) (bool, error) { return l.Delete(key) }

// Sweep removes entries whose deadline is at or before now. It returns the
// number removed.
func (l *Ledger) Sweep(now time.Time) int {
	l.opMu.RLock()
	defer l.opMu.RUnlock()
	if l.closed.Load() {
		return 0
	}
	nowNs := now.UnixNano()
	n := 0
	for i := range l.shards {
		s := &l.shards[i]
		s.mu.Lock()
		n += s.sweep(nowNs)
		s.mu.Unlock()
	}
	if n > 0 {
		l.counts.swept.Add(uint64(n))
	}
	return n
}

// SweepExpired sweeps using the configured clock.
func (l *Ledger) SweepExpired() int { return l.Sweep(l.now()) }

// Len sweeps expired entries and returns the number of live entries.
func (l *Ledger) Len() int {
	l.opMu.RLock()
	defer l.opMu.RUnlock()
	if l.closed.Load() {
		return 0
	}
	nowNs := l.now().UnixNano()
	n := 0
	removed := 0
	for i := range l.shards {
		s := &l.shards[i]
		s.mu.Lock()
		removed += s.sweep(nowNs)
		n += len(s.entries)
		s.mu.Unlock()
	}
	if removed > 0 {
		l.counts.swept.Add(uint64(removed))
	}
	return n
}

// Stats returns a consistent-enough operational snapshot. Expired entries
// are excluded from Keys.
func (l *Ledger) Stats() Stats {
	l.opMu.RLock()
	defer l.opMu.RUnlock()
	if l.closed.Load() {
		return Stats{Recovery: l.recovery}
	}
	nowNs := l.now().UnixNano()
	keys := 0
	removed := 0
	for i := range l.shards {
		s := &l.shards[i]
		s.mu.Lock()
		removed += s.sweep(nowNs)
		keys += len(s.entries)
		s.mu.Unlock()
	}
	if removed > 0 {
		l.counts.swept.Add(uint64(removed))
	}
	size, last, pending, _ := l.wal.stats()
	l.maintMu.Lock()
	maintErr := l.maintErr
	l.maintMu.Unlock()
	return Stats{
		Keys:           keys,
		WALBytes:       size,
		LastSequence:   last,
		PendingBytes:   pending,
		Accepted:       l.counts.accepted.Load(),
		Duplicates:     l.counts.duplicates.Load(),
		Deleted:        l.counts.deleted.Load(),
		Swept:          l.counts.swept.Load(),
		Recovery:       l.recovery,
		MaintenanceErr: errorString(maintErr),
	}
}

// LastMaintenanceError returns the most recent background compaction error.
func (l *Ledger) LastMaintenanceError() error {
	l.maintMu.Lock()
	defer l.maintMu.Unlock()
	return l.maintErr
}

// RecoveryInfo returns the recovery summary captured when the ledger opened.
func (l *Ledger) RecoveryInfo() RecoveryInfo { return l.recovery }

func errorString(err error) string {
	if err == nil {
		return ""
	}
	return err.Error()
}

func (l *Ledger) setMaintenanceError(err error) {
	l.maintMu.Lock()
	l.maintErr = err
	l.maintMu.Unlock()
}

func (l *Ledger) maintain() {
	defer close(l.bgDone)
	t := time.NewTicker(l.opt.SweepInterval)
	defer t.Stop()
	for {
		select {
		case <-l.bgStop:
			return
		case <-t.C:
			l.Sweep(l.now())
			if l.opt.MaxLogBytes > 0 {
				l.opMu.RLock()
				size, _, _, err := l.wal.stats()
				l.opMu.RUnlock()
				if err == nil && size >= l.opt.MaxLogBytes {
					if err := l.Compact(); err != nil && !errors.Is(err, ErrClosed) {
						l.setMaintenanceError(err)
					} else {
						l.setMaintenanceError(nil)
					}
				}
			}
		}
	}
}

// Compact writes a snapshot through seq and rotates the WAL. Records already
// covered by the snapshot are skipped on recovery.
func (l *Ledger) Compact() error {
	l.compactMu.Lock()
	defer l.compactMu.Unlock()
	l.opMu.Lock()
	defer l.opMu.Unlock()
	if l.closed.Load() {
		return ErrClosed
	}
	if err := l.wal.sync(); err != nil {
		return err
	}
	seq := l.wal.lastSeq()
	nowNs := l.now().UnixNano()

	entries := make([]snapshotEntry, 0, len(l.shards)*16)
	removed := 0
	for i := range l.shards {
		s := &l.shards[i]
		s.mu.Lock()
		removed += s.sweep(nowNs)
		for _, e := range s.entries {
			entries = append(entries, snapshotEntry{key: e.key, expiresAt: e.expiresAt})
		}
		s.mu.Unlock()
	}
	if removed > 0 {
		l.counts.swept.Add(uint64(removed))
	}
	if err := writeSnapshot(l.dir, seq, entries, l.opt.FileMode); err != nil {
		return err
	}

	newPath := filepath.Join(l.dir, walNewFileName)
	_ = os.Remove(newPath)
	newW, _, err := openWAL(newPath, seq, l.opt, nil)
	if err != nil {
		return err
	}
	old := l.wal
	if err := old.close(); err != nil {
		newW.close()
		if reopened, _, reopenErr := openWAL(filepath.Join(l.dir, walFileName), seq, l.opt, nil); reopenErr == nil {
			l.wal = reopened
		} else {
			err = errors.Join(err, reopenErr)
		}
		l.setMaintenanceError(err)
		return err
	}

	primary := filepath.Join(l.dir, walFileName)
	prev := filepath.Join(l.dir, walPrevFileName)
	recoverRotation := func(cause error) error {
		_ = newW.close()
		if _, statErr := os.Stat(primary); statErr != nil {
			if _, statPrev := os.Stat(prev); statPrev == nil {
				_ = os.Rename(prev, primary)
			} else if _, statNew := os.Stat(newPath); statNew == nil {
				_ = os.Rename(newPath, primary)
			}
		}
		reopened, _, reopenErr := openWAL(primary, seq, l.opt, nil)
		if reopenErr != nil {
			return errors.Join(cause, reopenErr)
		}
		l.wal = reopened
		return cause
	}
	_ = os.Remove(prev)
	if err := os.Rename(primary, prev); err != nil {
		return recoverRotation(fmt.Errorf("dedup: rotate WAL: %w", err))
	}
	if err := os.Rename(newPath, primary); err != nil {
		return recoverRotation(fmt.Errorf("dedup: install WAL: %w", err))
	}
	if err := syncDir(l.dir); err != nil {
		newW.path = primary
		l.wal = newW
		return fmt.Errorf("dedup: sync WAL rotation: %w", err)
	}
	newW.path = primary
	l.wal = newW
	return nil
}

// Close flushes and syncs the WAL, stops background maintenance, and releases
// the directory lock. It is safe to call more than once.
func (l *Ledger) Close() error {
	l.closeOnce.Do(func() {
		if l.bgStop != nil {
			close(l.bgStop)
			<-l.bgDone
		}
		l.opMu.Lock()
		l.closed.Store(true)
		err1 := l.wal.close()
		l.opMu.Unlock()
		err2 := l.lock.Close()
		l.closeErr = errors.Join(err1, err2)
	})
	return l.closeErr
}

func readWALBase(path string) (base uint64, exists bool, err error) {
	f, err := os.Open(path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return 0, false, nil
		}
		return 0, false, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return 0, true, err
	}
	if info.Size() < walHeaderSize {
		return 0, true, nil
	}
	var h [walHeaderSize]byte
	if _, err := f.ReadAt(h[:], 0); err != nil {
		return 0, true, err
	}
	base, err = decodeWALHeader(h[:])
	return base, true, err
}

// scanWALFile recovers one WAL file without starting a writer. It is used for
// the previous-generation WAL when a fallback snapshot is in use.
func scanWALFile(path string, maxRecord uint32, apply func(walRecord) error) (walRecovery, error) {
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return walRecovery{}, err
		}
		return walRecovery{}, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return walRecovery{}, err
	}
	size := info.Size()
	if size < walHeaderSize {
		return walRecovery{}, nil
	}
	var h [walHeaderSize]byte
	if _, err := f.ReadAt(h[:], 0); err != nil {
		return walRecovery{}, err
	}
	base, err := decodeWALHeader(h[:])
	if err != nil {
		return walRecovery{}, err
	}
	last, replayed, truncated, err := scanWAL(f, size, base, maxRecord, apply)
	if err != nil {
		return walRecovery{}, err
	}
	if truncated > 0 {
		if err := f.Truncate(size - truncated); err != nil {
			return walRecovery{}, err
		}
		if err := f.Sync(); err != nil {
			return walRecovery{}, err
		}
	}
	return walRecovery{
		baseSeq:        base,
		lastSeq:        last,
		replayed:       replayed,
		truncatedBytes: truncated,
	}, nil
}
