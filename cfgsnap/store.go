// Package cfgsnap is a crash-safe, persistent configuration snapshot store.
//
// Configuration is organized into namespaces of key/value pairs. Every batch
// commit and every rollback creates one new, monotonically numbered revision
// whose full namespace state can be read back at any later time, even after
// the process was killed mid-write and restarted.
//
// Durability and atomicity come from a write-ahead log:
//
//   - each batch is logged as a sequence of entry frames followed by exactly
//     one commit frame; recovery replays only complete entry+commit groups, so
//     a torn append can never expose a half-committed batch;
//   - the commit frame is fsynced before the batch becomes visible, so a
//     revision that reported success is always present after restart;
//   - revisions are assigned inside a single commit mutex, so revision numbers
//     can never go backwards or be reused.
//
// Reads are served from an in-memory multi-version structure built by replaying
// the log on Open. Each key keeps an immutable linked list of revisions, which
// makes historical snapshots lock-free once the revision number is captured.
package cfgsnap

import (
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

// Entry is one key change inside a batch. An empty Value with Delete set to
// false is a valid upsert of an empty value.
type Entry struct {
	Namespace string
	Key       string
	Value     []byte
	Delete    bool
}

// KeyValue is one key/value pair returned by snapshot reads.
type KeyValue struct {
	Key   string
	Value []byte
}

var (
	// ErrClosed is returned after Close has been called.
	ErrClosed = errors.New("cfgsnap: store is closed")
	// ErrEmptyBatch is returned when Commit receives no entries.
	ErrEmptyBatch = errors.New("cfgsnap: batch must contain at least one entry")
	// ErrInvalidEntry is returned when a namespace or key is empty or too large.
	ErrInvalidEntry = errors.New("cfgsnap: invalid batch entry")
	// ErrInvalidRevision is returned for revisions past the head revision.
	ErrInvalidRevision = errors.New("cfgsnap: invalid revision")
	// ErrLocked is returned when another process already has the store open.
	ErrLocked = errors.New("cfgsnap: store directory is locked by another process")
)

// revisionNode is an immutable point on a key's version chain.
type revisionNode struct {
	rev    uint64
	delete bool
	value  []byte
	prev   *revisionNode
}

// keyState is the mutable head of one key's chain. All access is guarded by
// the owning namespace's mutex.
type keyState struct {
	head *revisionNode
}

// namespace holds the live keys of one namespace.
type namespace struct {
	mu   sync.RWMutex
	keys map[string]*keyState
}

// Store is an open configuration snapshot store. A Store is safe for
// concurrent use by many goroutines.
type Store struct {
	dir      string
	wal      *walWriter
	lockFile *os.File

	// commitMu serializes all writers: WAL append, revision assignment and
	// in-memory publication happen as one indivisible step.
	commitMu sync.Mutex

	nsMu sync.RWMutex
	nss  map[string]*namespace

	headRev uint64
	closed  atomic.Bool
	fatal   atomic.Bool

	groupCh    chan *commitRequest
	groupDone  chan struct{}
	groupStop  chan struct{}
	groupTimer *time.Ticker
}

// Option configures a Store at Open time.
type Option func(*config)

type config struct {
	sync       bool
	group      bool
	groupEvery time.Duration
}

// WithGroupCommit coalesces concurrent commits onto a background fsync
// thread. Every commit is still individually atomically logged and recovers
// exactly, but many revisions share one disk flush, which keeps per-commit
// durability while removing the one-fsync-per-commit bottleneck. A commit is
// made durable at most d after it was submitted (default when d is zero:
// 200us); Close waits for every queued commit to finish.
func WithGroupCommit(d time.Duration) Option {
	return func(c *config) {
		c.group = true
		c.groupEvery = d
	}
}

// WithoutSync disables fsync on each commit. Writes stay atomic and
// crash-consistent against process crashes, but a power loss may discard the
// most recent commits that the operating system had not flushed yet. It is
// intended for throughput-focused deployments with their own disk caches.
func WithoutSync() Option {
	return func(c *config) { c.sync = false }
}

// Open opens (or creates) a persistent store inside dir. The directory is
// exclusively locked so two processes can never open the same data directory
// at the same time.
func Open(dir string, opts ...Option) (*Store, error) {
	cfg := config{sync: true}
	for _, opt := range opts {
		opt(&cfg)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}

	lockPath := filepath.Join(dir, lockFileName)
	lockFile, err := os.OpenFile(lockPath, os.O_CREATE|os.O_RDWR, 0o644)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(lockFile.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		lockFile.Close()
		if errors.Is(err, syscall.EWOULDBLOCK) {
			return nil, ErrLocked
		}
		return nil, err
	}

	s := &Store{
		dir:      dir,
		lockFile: lockFile,
		nss:      make(map[string]*namespace),
	}

	if err := s.recover(cfg.sync); err != nil {
		lockFile.Close()
		return nil, err
	}
	if cfg.group {
		s.startGroupCommit(cfg.groupEvery)
	}
	return s, nil
}

// replayBatch applies one committed group of entries to the in-memory tree.
// Entries are applied in their logged order, which is identical during live
// commits and WAL replay because the log is the single source of truth.
func (s *Store) replayBatch(entries []Entry, rev uint64) {
	for _, e := range entries {
		ns := s.namespaceForWrite(e.Namespace)
		ns.mu.Lock()
		ks := ns.keys[e.Key]
		if ks == nil {
			ks = &keyState{}
			ns.keys[e.Key] = ks
		}
		node := &revisionNode{
			rev:    rev,
			delete: e.Delete,
			value:  append([]byte(nil), e.Value...),
			prev:   ks.head,
		}
		ks.head = node
		ns.mu.Unlock()
	}
	atomic.StoreUint64(&s.headRev, rev)
}

// recover replays every WAL segment, dropping only an uncommitted trailing
// batch (or torn tail) left by a crashed process, then opens a fresh segment
// for new writes.
func (s *Store) recover(sync bool) error {
	if err := os.MkdirAll(filepath.Join(s.dir, walDirName), 0o755); err != nil {
		return err
	}
	segments, err := readSegments(s.dir)
	if err != nil {
		return err
	}

	var pending []Entry
	var lastRev uint64

	applyCommit := func(rev uint64, count uint32) error {
		if uint64(count) != uint64(len(pending)) {
			return fmt.Errorf("%w: revision %d declares %d entries, found %d",
				errCorruptRecord, rev, count, len(pending))
		}
		if rev != lastRev+1 {
			return fmt.Errorf("%w: revision gap, expected %d got %d",
				errCorruptRecord, lastRev+1, rev)
		}
		s.replayBatch(pending, rev)
		lastRev = rev
		pending = pending[:0]
		return nil
	}

	for i, path := range segments {
		recs, cleanOffset, readErr := readSegment(path)
		torn := errors.Is(readErr, errTornTail)
		if readErr != nil && !torn {
			return readErr
		}
		if torn && i != len(segments)-1 {
			return fmt.Errorf("%w: torn segment followed by sealed segment %s",
				errCorruptRecord, filepath.Base(path))
		}

		for _, rec := range recs {
			switch rec.recType {
			case recEntry:
				e, rev, err := decodeEntry(rec.payload)
				if err != nil {
					return err
				}
				if rev != lastRev+1 {
					return fmt.Errorf("%w: entry revision %d, expected %d",
						errCorruptRecord, rev, lastRev+1)
				}
				pending = append(pending, e)
			case recCommit:
				rev, count, err := decodeCommit(rec.payload)
				if err != nil {
					return err
				}
				if err := applyCommit(rev, count); err != nil {
					return err
				}
			default:
				return fmt.Errorf("%w: unknown record type %d", errCorruptRecord, rec.recType)
			}
		}

		if torn {
			if err := truncateTail(path, cleanOffset); err != nil {
				return err
			}
		}
		// A batch is allowed to span segments, so pending entries survive clean
		// segment boundaries. Only a torn tail (a real mid-frame crash) drops
		// the trailing, never-committed entries here; a fully written but
		// uncommitted batch simply stays pending to the last segment and is
		// discarded with it when no commit frame ever follows.
		if torn {
			pending = pending[:0]
		}
	}
	// End of log without a closing commit frame: the last batch never
	// committed, so it must not become visible.
	pending = pending[:0]

	s.headRev = lastRev
	nextIndex := 0
	if len(segments) > 0 {
		if idx, ok := segmentIndex(filepath.Base(segments[len(segments)-1])); ok {
			nextIndex = idx + 1
		}
	}
	wal, err := openWALWriter(s.dir, sync, nextIndex)
	if err != nil {
		return err
	}
	s.wal = wal
	return nil
}

func (s *Store) checkOpen() error {
	if s.closed.Load() {
		return ErrClosed
	}
	if s.fatal.Load() {
		return errors.New("cfgsnap: store is failed after a wal write error; reopen required")
	}
	return nil
}

// namespaceForWrite returns the namespace, creating it under nsMu. Callers
// must hold commitMu.
func (s *Store) namespaceForWrite(name string) *namespace {
	s.nsMu.RLock()
	ns := s.nss[name]
	s.nsMu.RUnlock()
	if ns != nil {
		return ns
	}
	s.nsMu.Lock()
	ns = s.nss[name]
	if ns == nil {
		ns = &namespace{keys: make(map[string]*keyState)}
		s.nss[name] = ns
	}
	s.nsMu.Unlock()
	return ns
}

func (s *Store) namespaceForRead(name string) *namespace {
	s.nsMu.RLock()
	ns := s.nss[name]
	s.nsMu.RUnlock()
	return ns
}

func validateBatch(batch []Entry) error {
	if len(batch) == 0 {
		return ErrEmptyBatch
	}
	for i := range batch {
		if batch[i].Namespace == "" || batch[i].Key == "" {
			return ErrInvalidEntry
		}
		if len(batch[i].Namespace) > maxNameSize ||
			len(batch[i].Key) > maxNameSize ||
			len(batch[i].Value) > maxValueSize {
			return ErrInvalidEntry
		}
	}
	return nil
}

// Commit atomically applies all entries and returns the new revision number.
// Either every entry in the batch becomes visible together at the returned
// revision or none of them do; a crash while Commit is in progress leaves the
// pre-batch state on restart. The context is checked only before durable I/O
// starts, since a logged batch must still be applied to completion.
func (s *Store) Commit(ctx context.Context, batch []Entry) (uint64, error) {
	if err := s.checkOpen(); err != nil {
		return 0, err
	}
	if err := validateBatch(batch); err != nil {
		return 0, err
	}
	if err := ctx.Err(); err != nil {
		return 0, err
	}

	// Defensive copy: the caller may reuse or mutate these slices after return.
	entries := make([]Entry, len(batch))
	copy(entries, batch)

	if s.groupCh != nil {
		return s.commitGroup(ctx, entries)
	}

	s.commitMu.Lock()
	defer s.commitMu.Unlock()
	if err := s.checkOpen(); err != nil {
		return 0, err
	}

	newRev := atomic.LoadUint64(&s.headRev) + 1
	if err := s.logOnly(entries, newRev); err != nil {
		s.fatal.Store(true)
		return 0, err
	}
	if err := s.wal.commitPoint(); err != nil {
		s.fatal.Store(true)
		return 0, err
	}

	s.replayBatch(entries, newRev)
	return newRev, nil
}

// CurrentRevision returns the newest committed revision, or 0 on an empty
// store.
func (s *Store) CurrentRevision() (uint64, error) {
	if err := s.checkOpen(); err != nil {
		return 0, err
	}
	return atomic.LoadUint64(&s.headRev), nil
}

// keyAt walks the immutable chain to the newest node with rev <= atRev. A
// nil result means the key did not exist at that revision.
func keyAt(ks *keyState, atRev uint64) *revisionNode {
	for node := ks.head; node != nil; node = node.prev {
		if node.rev <= atRev {
			return node
		}
	}
	return nil
}

// Get returns the value of one key at revision rev. Passing rev 0 means the
// current head revision. The second result is false if the key did not exist
// (or was deleted) at that revision. Returned bytes are an independent copy.
func (s *Store) Get(nsName, key string, rev uint64) ([]byte, bool, error) {
	if err := s.checkOpen(); err != nil {
		return nil, false, err
	}
	head := atomic.LoadUint64(&s.headRev)
	if rev == 0 {
		rev = head
	}
	if rev > head {
		return nil, false, ErrInvalidRevision
	}
	ns := s.namespaceForRead(nsName)
	if ns == nil {
		return nil, false, nil
	}
	ns.mu.RLock()
	node := keyAt(ns.keys[key], rev)
	ns.mu.RUnlock()
	if node == nil || node.delete {
		return nil, false, nil
	}
	return append([]byte(nil), node.value...), true, nil
}

// SnapshotAt returns the complete state of one namespace at revision rev.
// Passing rev 0 means the current head revision. Keys are returned in sorted
// order and every value is an independent copy, so the result stays immutable
// even while later commits mutate the store. A never-existing namespace
// returns (nil, nil).
func (s *Store) SnapshotAt(nsName string, rev uint64) ([]KeyValue, error) {
	if err := s.checkOpen(); err != nil {
		return nil, err
	}
	head := atomic.LoadUint64(&s.headRev)
	if rev == 0 {
		rev = head
	}
	if rev > head {
		return nil, ErrInvalidRevision
	}
	ns := s.namespaceForRead(nsName)
	if ns == nil {
		return nil, nil
	}

	ns.mu.RLock()
	defer ns.mu.RUnlock()
	snapshot := make([]KeyValue, 0, len(ns.keys))
	for key, ks := range ns.keys {
		node := keyAt(ks, rev)
		if node == nil || node.delete {
			continue
		}
		snapshot = append(snapshot, KeyValue{
			Key:   key,
			Value: append([]byte(nil), node.value...),
		})
	}
	sort.Slice(snapshot, func(i, j int) bool { return snapshot[i].Key < snapshot[j].Key })
	return snapshot, nil
}

// Namespaces returns the names of every namespace that currently holds at
// least one key, in sorted order.
func (s *Store) Namespaces() ([]string, error) {
	if err := s.checkOpen(); err != nil {
		return nil, err
	}
	s.nsMu.RLock()
	names := make([]string, 0, len(s.nss))
	for name := range s.nss {
		names = append(names, name)
	}
	s.nsMu.RUnlock()

	head := atomic.LoadUint64(&s.headRev)
	alive := names[:0]
	for _, name := range names {
		ns := s.namespaceForRead(name)
		ns.mu.RLock()
		exists := false
		for _, ks := range ns.keys {
			node := keyAt(ks, head)
			if node != nil && !node.delete {
				exists = true
				break
			}
		}
		ns.mu.RUnlock()
		if exists {
			alive = append(alive, name)
		}
	}
	sort.Strings(alive)
	return alive, nil
}

// namespaceStateAt captures the full desired state of a namespace at rev as
// an upsert map, including keys that existed then. Caller holds no locks.
func (s *Store) namespaceStateAt(ns *namespace, rev uint64) map[string][]byte {
	ns.mu.RLock()
	defer ns.mu.RUnlock()
	state := make(map[string][]byte, len(ns.keys))
	for key, ks := range ns.keys {
		node := keyAt(ks, rev)
		if node == nil || node.delete {
			continue
		}
		state[key] = append([]byte(nil), node.value...)
	}
	return state
}

// Rollback restores the entire store to the state it had at targetRev and
// records that restoration as a new, strictly greater revision which is
// returned. The target revision itself is never modified or removed, so every
// historical snapshot stays readable. The restoration diff is written as one
// atomic batch: a crash during rollback leaves either the pre-rollback state
// or the fully restored state on restart, never a partial mix.
func (s *Store) Rollback(ctx context.Context, targetRev uint64) (uint64, error) {
	if err := s.checkOpen(); err != nil {
		return 0, err
	}
	if targetRev == 0 {
		return 0, ErrInvalidRevision
	}
	head := atomic.LoadUint64(&s.headRev)
	if targetRev > head {
		return 0, ErrInvalidRevision
	}
	if err := ctx.Err(); err != nil {
		return 0, err
	}
	if targetRev == head {
		return head, nil
	}

	// Build the restoration diff while only holding short-lived read locks,
	// then publish it through the same serialized commit path.
	s.nsMu.RLock()
	nsNames := make([]string, 0, len(s.nss))
	for name := range s.nss {
		nsNames = append(nsNames, name)
	}
	s.nsMu.RUnlock()
	sort.Strings(nsNames)

	var batch []Entry
	for _, name := range nsNames {
		ns := s.namespaceForRead(name)
		target := s.namespaceStateAt(ns, targetRev)

		ns.mu.RLock()
		for key, ks := range ns.keys {
			node := keyAt(ks, head)
			current := node != nil && !node.delete
			wantValue, wanted := target[key]
			switch {
			case wanted && !current:
				batch = append(batch, Entry{Namespace: name, Key: key, Value: wantValue})
			case wanted && current && !bytes.Equal(node.value, wantValue):
				batch = append(batch, Entry{Namespace: name, Key: key, Value: wantValue})
			case !wanted && current:
				batch = append(batch, Entry{Namespace: name, Key: key, Delete: true})
			}
		}
		ns.mu.RUnlock()
	}

	if len(batch) == 0 {
		// States are already equal even though revisions differ; still emit a
		// marker commit so callers observe a new revision for the rollback.
		batch = []Entry{{Namespace: rollbackNamespace, Key: rollbackKey, Value: u64Bytes(targetRev)}}
	}
	return s.Commit(ctx, batch)
}

const (
	rollbackNamespace = "__cfgsnap_rollback__"
	rollbackKey       = "marker"
)

func u64Bytes(v uint64) []byte {
	b := make([]byte, 8)
	binary.BigEndian.PutUint64(b, v)
	return b
}

// Stats reports coarse store counters for observability.
type Stats struct {
	Revision   uint64
	Namespaces int
	Keys       int
}

// Stats returns current store counters. Key counting takes read locks on each
// namespace and is intended for diagnostics rather than hot paths.
func (s *Store) Stats() (Stats, error) {
	if err := s.checkOpen(); err != nil {
		return Stats{}, err
	}
	var st Stats
	st.Revision = atomic.LoadUint64(&s.headRev)
	s.nsMu.RLock()
	st.Namespaces = len(s.nss)
	nss := make([]*namespace, 0, len(s.nss))
	for _, ns := range s.nss {
		nss = append(nss, ns)
	}
	s.nsMu.RUnlock()
	for _, ns := range nss {
		ns.mu.RLock()
		st.Keys += len(ns.keys)
		ns.mu.RUnlock()
	}
	return st, nil
}

// Close flushes the WAL, releases the directory lock and marks the store
// unusable. It is safe to call once; subsequent calls return ErrClosed.
func (s *Store) Close() error {
	if !s.closed.CompareAndSwap(false, true) {
		return ErrClosed
	}
	if s.groupCh != nil {
		close(s.groupStop)
		<-s.groupDone
		s.groupTimer.Stop()
	}
	s.commitMu.Lock()
	defer s.commitMu.Unlock()

	var err error
	if s.wal != nil {
		err = s.wal.close()
	}
	if s.lockFile != nil {
		if unlockErr := syscall.Flock(int(s.lockFile.Fd()), syscall.LOCK_UN); unlockErr != nil && err == nil {
			err = unlockErr
		}
		if closeErr := s.lockFile.Close(); closeErr != nil && err == nil {
			err = closeErr
		}
	}
	return err
}
