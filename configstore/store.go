// Package configstore provides a durable, concurrent, versioned hierarchical
// configuration tree for direct import by a configuration delivery center.
//
// Every successful batch is encoded as one checksummed WAL frame and fsynced
// before its immutable version snapshot is published. Recovery replays only
// complete frames and truncates a torn tail, which gives strict monotonic
// versions and prevents partially applied cross-path batches after a restart.
package configstore

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"sync/atomic"
	"time"
)

// Snapshot is an immutable, consistent point-in-time view of the tree.
// A Snapshot may be retained safely while later commits and garbage collection
// advance the store.
type Snapshot struct {
	version   uint64
	root      *Node
	createdAt time.Time
}

// Version returns the monotonic commit version represented by this snapshot.
func (s *Snapshot) Version() uint64 { return s.version }

// CreatedAt returns the commit timestamp stored in the WAL record.
func (s *Snapshot) CreatedAt() time.Time { return s.createdAt }

// Root returns the immutable root node.
func (s *Snapshot) Root() *Node { return s.root }

// Get returns the scalar at path in this consistent snapshot.
func (s *Snapshot) Get(path string) ([]byte, bool, error) {
	parts, err := ParsePath(path)
	if err != nil {
		return nil, false, err
	}
	value, ok := s.root.Get(parts)
	return value, ok, nil
}

// Subtree returns the immutable node at path. The returned node is always a
// coherent subtree of this snapshot.
func (s *Snapshot) Subtree(path string) (*Node, error) {
	parts, err := ParsePath(path)
	if err != nil {
		return nil, err
	}
	node, ok := s.root.Lookup(parts)
	if !ok {
		return nil, fmt.Errorf("%w: %s", ErrPathNotFound, PathString(parts))
	}
	return node, nil
}

// RetentionPolicy controls safe historical-version reclamation.
type RetentionPolicy struct {
	// KeepLast retains the newest KeepLast committed versions, including the
	// current version. Zero combined with zero MaxAge retains every version.
	KeepLast uint64
	// MaxAge retains versions whose commit age is at most MaxAge. Zero disables
	// time-based expiration.
	MaxAge time.Duration
	// WALCompactionBytes triggers automatic compaction after the WAL reaches
	// this size. Zero uses the default 32 MiB.
	WALCompactionBytes int64
}

// Option configures a Store.
type Option func(*options)

type options struct {
	retention    RetentionPolicy
	hasRetention bool
	autoReclaim  bool
}

// WithRetentionPolicy sets the initial retention policy.
func WithRetentionPolicy(policy RetentionPolicy) Option {
	return func(options *options) {
		options.retention = normalizeRetentionPolicy(policy)
		options.hasRetention = true
	}
}

// WithAutoReclaim enables or disables background-index pruning and size-based
// WAL compaction after commits. It is enabled by default. Explicit Reclaim is
// always available.
func WithAutoReclaim(enabled bool) Option {
	return func(options *options) { options.autoReclaim = enabled }
}

// Store is a persistent hierarchical configuration tree.
type Store struct {
	dir      string
	walPath  string
	lockFile *os.File
	wal      *os.File

	commitMu  sync.Mutex
	closeOnce sync.Once
	closed    atomic.Bool
	broken    atomic.Bool

	current atomic.Pointer[Snapshot]
	index   atomic.Pointer[versionIndex]

	policy   atomic.Pointer[RetentionPolicy]
	pinnedMu sync.RWMutex
	pinned   map[uint64]struct{}

	autoReclaim bool
	walBytes    int64
}

type versionIndex struct {
	versions map[uint64]*Snapshot
}

// VersionInfo describes one retained version.
type VersionInfo struct {
	Version   uint64
	CreatedAt time.Time
	Current   bool
	Pinned    bool
}

// DiskStats describes on-disk and logical tree size.
type DiskStats struct {
	Directory     string
	WALBytes      int64
	DiskBytes     int64
	LogicalBytes  int64
	Amplification float64
}

// Stats returns a point-in-time operational snapshot of the store.
type Stats struct {
	CurrentVersion   uint64
	RetainedVersions int
	WALBytes         int64
	DiskBytes        int64
	LogicalBytes     int64
	Amplification    float64
	AutoReclaim      bool
	Retention        RetentionPolicy
}

func normalizeRetentionPolicy(policy RetentionPolicy) RetentionPolicy {
	if policy.WALCompactionBytes <= 0 {
		policy.WALCompactionBytes = 32 << 20
	}
	return policy
}

func defaultRetentionPolicy() RetentionPolicy {
	return RetentionPolicy{KeepLast: 64, WALCompactionBytes: 32 << 20}
}

// Open opens or creates a store in dir. The directory is created with 0700
// permissions and the store takes an exclusive process lock.
func Open(dir string, opts ...Option) (*Store, error) {
	if dir == "" {
		return nil, fmt.Errorf("%w: empty directory", ErrInvalidPath)
	}
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, fmt.Errorf("create store directory: %w", err)
	}

	lockPath := filepath.Join(dir, lockFileName)
	lockFile, err := os.OpenFile(lockPath, os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, fmt.Errorf("open lock file: %w", err)
	}
	if err := acquireFileLock(lockFile); err != nil {
		_ = lockFile.Close()
		return nil, fmt.Errorf("acquire store lock: %w", err)
	}

	config := options{autoReclaim: true}
	for _, option := range opts {
		option(&config)
	}
	policy := defaultRetentionPolicy()
	if config.hasRetention {
		policy = config.retention
	}

	removeStaleCompactTemp(dir)
	walPath := filepath.Join(dir, walFileName)
	_, statErr := os.Stat(walPath)
	wal, err := openWAL(walPath)
	if err != nil {
		_ = releaseFileLock(lockFile)
		_ = lockFile.Close()
		return nil, fmt.Errorf("open WAL: %w", err)
	}
	if isNotExist(statErr) {
		if err := syncDirectory(dir); err != nil {
			_ = wal.Close()
			_ = releaseFileLock(lockFile)
			_ = lockFile.Close()
			return nil, fmt.Errorf("sync new WAL directory: %w", err)
		}
	}

	store := &Store{
		dir:         dir,
		walPath:     walPath,
		lockFile:    lockFile,
		wal:         wal,
		pinned:      make(map[uint64]struct{}),
		autoReclaim: config.autoReclaim,
	}
	store.policy.Store(&policy)

	records, _, err := scanWAL(wal)
	if err != nil {
		_ = wal.Close()
		_ = releaseFileLock(lockFile)
		_ = lockFile.Close()
		return nil, fmt.Errorf("recover WAL: %w", err)
	}

	versions := make(map[uint64]*Snapshot, len(records)+1)
	emptySnapshot := &Snapshot{version: 0, root: newRootNode()}
	versions[0] = emptySnapshot
	current := emptySnapshot

	for _, record := range records {
		switch record.Kind {
		case kindSnapshot:
			if record.Root == nil {
				return nil, errors.New("configstore: snapshot record has no root")
			}
			snapshot := &Snapshot{
				version:   record.Version,
				root:      record.Root,
				createdAt: time.Unix(0, record.Timestamp),
			}
			versions[record.Version] = snapshot
			current = snapshot
		case kindBatch:
			if record.Version != current.Version()+1 {
				return nil, fmt.Errorf("configstore: non-contiguous WAL version %d after %d", record.Version, current.Version())
			}
			root, applyErr := applyChanges(current.Root(), record.Changes)
			if applyErr != nil {
				return nil, fmt.Errorf("replay version %d: %w", record.Version, applyErr)
			}
			snapshot := &Snapshot{
				version:   record.Version,
				root:      root,
				createdAt: time.Unix(0, record.Timestamp),
			}
			versions[record.Version] = snapshot
			current = snapshot
		default:
			return nil, fmt.Errorf("configstore: unsupported WAL record kind %d", record.Kind)
		}
	}

	store.current.Store(current)
	store.index.Store(&versionIndex{versions: versions})
	if info, statErr := wal.Stat(); statErr == nil {
		store.walBytes = info.Size()
	}
	return store, nil
}

// Current returns the latest committed consistent snapshot.
func (s *Store) Current() *Snapshot {
	return s.current.Load()
}

// Version returns a retained historical snapshot.
func (s *Store) Version(version uint64) (*Snapshot, error) {
	index := s.index.Load()
	snapshot, ok := index.versions[version]
	if !ok {
		return nil, fmt.Errorf("%w: %d", ErrVersionNotFound, version)
	}
	return snapshot, nil
}

// Get reads a scalar from the current version.
func (s *Store) Get(path string) ([]byte, bool, error) {
	return s.Current().Get(path)
}

// GetVersion reads a scalar from a retained historical version.
func (s *Store) GetVersion(version uint64, path string) ([]byte, bool, error) {
	snapshot, err := s.Version(version)
	if err != nil {
		return nil, false, err
	}
	return snapshot.Get(path)
}

// Subtree returns an immutable subtree from the current version.
func (s *Store) Subtree(path string) (*Node, error) {
	return s.Current().Subtree(path)
}

// SubtreeVersion returns an immutable subtree from a retained version.
func (s *Store) SubtreeVersion(version uint64, path string) (*Node, error) {
	snapshot, err := s.Version(version)
	if err != nil {
		return nil, err
	}
	return snapshot.Subtree(path)
}

// History returns retained versions in ascending version order.
func (s *Store) History() []VersionInfo {
	index := s.index.Load()
	currentVersion := s.Current().Version()
	s.pinnedMu.RLock()
	pinned := make(map[uint64]struct{}, len(s.pinned))
	for version := range s.pinned {
		pinned[version] = struct{}{}
	}
	s.pinnedMu.RUnlock()

	history := make([]VersionInfo, 0, len(index.versions))
	for version, snapshot := range index.versions {
		_, isPinned := pinned[version]
		history = append(history, VersionInfo{
			Version:   version,
			CreatedAt: snapshot.CreatedAt(),
			Current:   version == currentVersion,
			Pinned:    isPinned,
		})
	}
	sort.Slice(history, func(i, j int) bool { return history[i].Version < history[j].Version })
	return history
}

// Policy returns the active retention policy.
func (s *Store) Policy() RetentionPolicy {
	return *s.policy.Load()
}

// SetRetentionPolicy atomically replaces the retention policy used by automatic
// reclaim and explicit Reclaim.
func (s *Store) SetRetentionPolicy(policy RetentionPolicy) {
	normalized := normalizeRetentionPolicy(policy)
	s.policy.Store(&normalized)
}

// PinVersion prevents a retained version from being removed by retention.
func (s *Store) PinVersion(version uint64) error {
	if _, err := s.Version(version); err != nil {
		return err
	}
	s.pinnedMu.Lock()
	s.pinned[version] = struct{}{}
	s.pinnedMu.Unlock()
	return nil
}

// UnpinVersion removes a version pin.
func (s *Store) UnpinVersion(version uint64) {
	s.pinnedMu.Lock()
	delete(s.pinned, version)
	s.pinnedMu.Unlock()
}

// Commit atomically applies all changes as one new monotonic version.
// The batch is durable and visible only after its single WAL frame is fsynced.
func (s *Store) Commit(changes []Change) (uint64, error) {
	return s.commit(changes)
}

func (s *Store) commit(changes []Change) (uint64, error) {
	if err := validateChanges(changes); err != nil {
		return 0, err
	}

	s.commitMu.Lock()
	defer s.commitMu.Unlock()

	if s.closed.Load() {
		return 0, ErrClosed
	}
	if s.broken.Load() {
		return 0, ErrStoreBroken
	}

	current := s.current.Load()
	version := current.Version() + 1
	committedAt := time.Now()

	root, err := applyChanges(current.Root(), changes)
	if err != nil {
		return 0, err
	}
	payload, err := encodeBatchPayload(version, committedAt, changes)
	if err != nil {
		return 0, err
	}
	frame := encodeFrame(payload)
	if err := appendFrame(s.wal, frame); err != nil {
		s.broken.Store(true)
		return 0, fmt.Errorf("append commit %d to WAL: %w", version, err)
	}

	snapshot := &Snapshot{version: version, root: root, createdAt: committedAt}
	s.current.Store(snapshot)
	s.addVersion(snapshot)
	s.walBytes += int64(len(frame))

	if s.autoReclaim {
		_, _ = s.reclaimLocked(time.Now(), false)
	}
	return version, nil
}

func (s *Store) addVersion(snapshot *Snapshot) {
	oldIndex := s.index.Load()
	versions := make(map[uint64]*Snapshot, len(oldIndex.versions)+1)
	for version, existing := range oldIndex.versions {
		versions[version] = existing
	}
	versions[snapshot.Version()] = snapshot
	s.index.Store(&versionIndex{versions: versions})
}

// RollbackToVersion creates a new current version containing the complete tree
// state of version. Old versions remain available and version numbers keep
// increasing; rollback never moves the durable version counter backwards.
func (s *Store) RollbackToVersion(version uint64) (uint64, error) {
	target, err := s.Version(version)
	if err != nil {
		return 0, err
	}
	current := s.Current()
	changes := diffChanges(current.Root(), target.Root(), nil)
	return s.Commit(changes)
}

// RestoreVersion is an alias for RollbackToVersion.
func (s *Store) RestoreVersion(version uint64) (uint64, error) {
	return s.RollbackToVersion(version)
}

// DiskStats measures directory bytes and the encoded size of the current tree.
func (s *Store) DiskStats() (DiskStats, error) {
	var diskBytes int64
	err := filepath.WalkDir(s.dir, func(path string, entry os.DirEntry, walkErr error) error {
		if walkErr != nil {
			return walkErr
		}
		if entry.IsDir() {
			return nil
		}
		info, err := entry.Info()
		if err != nil {
			return err
		}
		diskBytes += info.Size()
		return nil
	})
	if err != nil {
		return DiskStats{}, err
	}

	walInfo, err := os.Stat(s.walPath)
	if err != nil {
		return DiskStats{}, err
	}
	logicalBytes := nodeEncodedSize(s.Current().Root())
	amplification := 0.0
	if logicalBytes > 0 {
		amplification = float64(diskBytes) / float64(logicalBytes)
	}
	return DiskStats{
		Directory:     s.dir,
		WALBytes:      walInfo.Size(),
		DiskBytes:     diskBytes,
		LogicalBytes:  logicalBytes,
		Amplification: amplification,
	}, nil
}

// Stats returns retention and space metrics.
func (s *Store) Stats() Stats {
	disk, err := s.DiskStats()
	if err != nil {
		disk = DiskStats{WALBytes: s.walBytes}
	}
	return Stats{
		CurrentVersion:   s.Current().Version(),
		RetainedVersions: len(s.index.Load().versions),
		WALBytes:         disk.WALBytes,
		DiskBytes:        disk.DiskBytes,
		LogicalBytes:     disk.LogicalBytes,
		Amplification:    disk.Amplification,
		AutoReclaim:      s.autoReclaim,
		Retention:        s.Policy(),
	}
}

// Close flushes? Every commit is already fsynced. It releases the WAL and lock.
func (s *Store) Close() error {
	var closeErr error
	s.closeOnce.Do(func() {
		s.closed.Store(true)
		s.commitMu.Lock()
		s.commitMu.Unlock()

		if s.wal != nil {
			if err := s.wal.Close(); err != nil && closeErr == nil {
				closeErr = err
			}
		}
		if s.lockFile != nil {
			if err := releaseFileLock(s.lockFile); err != nil && closeErr == nil {
				closeErr = err
			}
			if err := s.lockFile.Close(); err != nil && closeErr == nil {
				closeErr = err
			}
		}
	})
	return closeErr
}
