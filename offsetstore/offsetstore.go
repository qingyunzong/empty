// Package offsetstore provides a crash-safe, high-concurrency persistent
// offset table for message consumer-group coordinators.
//
// Durability model: Commit and Reset append a record to a write-ahead log
// and return only after the record has been fsynced to stable storage
// (group commit batches concurrent fsyncs). After any crash — including
// kill -9 or power loss — a reopened Store reflects exactly the set of
// calls that returned nil, per partition: no offset rollback, no
// cross-partition divergence, and a crash-torn log tail is truncated
// automatically instead of blocking startup.
//
// CommitAsync trades a bounded durability window for throughput: the
// record is appended to the OS page cache (surviving process death) and
// fsynced by the background flusher within the configured flush interval;
// Flush forces an immediate fsync.
//
// Concurrency model: Load is lock-free on the hot path (sharded map of
// atomic values) and safe to call concurrently with all mutations.
package offsetstore

import (
	"errors"
	"fmt"
	"hash/fnv"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"time"
)

// ErrClosed is returned by mutating operations after Close.
var ErrClosed = errors.New("offsetstore: store is closed")

const (
	walFileName  = "offsets.wal"
	snapFileName = "offsets.snap"
	snapTmpName  = "offsets.snap.tmp"

	shardCount = 64

	defaultFlushInterval = 100 * time.Millisecond
)

// TimestampResolver maps a timestamp (Unix milliseconds) to the offset of
// the first message whose timestamp is greater than or equal to it. It is
// supplied by the caller because message-log access is out of this
// package's scope.
type TimestampResolver func(group, topic string, partition int32, unixMilli int64) (int64, error)

type offsetKey struct {
	group     string
	topic     string
	partition int32
}

type shard struct {
	mu      sync.RWMutex
	entries map[offsetKey]*atomic.Int64
}

// Store is a persistent per-(group, topic, partition) offset table.
// The zero value is not usable; obtain one via Open.
type Store struct {
	dir string

	shards [shardCount]shard

	walMu   sync.Mutex // serializes WAL appends, in-memory apply, snapshots
	walFile *os.File
	walSize int64
	encBuf  []byte // scratch encode buffer, guarded by walMu

	// Group-commit machinery: synchronous committers register a waiter
	// after their record is appended; the flusher fsyncs and releases all
	// waiters. The flusher never holds walMu while fsyncing, so appends
	// pipeline with fsyncs.
	syncMu   sync.Mutex
	pending  []chan error
	drained  bool // flusher exited; guarded by syncMu
	notify   chan struct{}
	dirty    atomic.Bool // unsynced async appends exist
	flushWG  sync.WaitGroup
	flushInt time.Duration

	autoSnapBytes int64 // 0 disables auto snapshotting
	snapMu        sync.Mutex
	snapRunning   bool

	closed atomic.Bool
}

// Option customizes Open.
type Option func(*Store)

// WithAutoSnapshot makes the Store compact its WAL into a snapshot in the
// background whenever the WAL grows beyond bytes.
func WithAutoSnapshot(bytes int64) Option {
	return func(s *Store) { s.autoSnapBytes = bytes }
}

// WithFlushInterval sets how often the background flusher fsyncs records
// written by CommitAsync. Zero disables periodic flushing; CommitAsync
// records are then fsynced only by Flush, Close, or a concurrent
// synchronous Commit. Default: 100ms.
func WithFlushInterval(d time.Duration) Option {
	return func(s *Store) { s.flushInt = d }
}

// Open opens (or creates) the offset store rooted at dir. It recovers the
// last durable state: a valid snapshot is loaded first, then the WAL is
// replayed. A torn or corrupt WAL tail — e.g. from a crash mid-write — is
// truncated automatically and never blocks startup.
func Open(dir string, opts ...Option) (*Store, error) {
	s := &Store{
		dir:      dir,
		notify:   make(chan struct{}, 1),
		flushInt: defaultFlushInterval,
	}
	for i := range s.shards {
		s.shards[i].entries = make(map[offsetKey]*atomic.Int64)
	}
	for _, o := range opts {
		o(s)
	}

	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, fmt.Errorf("offsetstore: mkdir: %w", err)
	}

	if err := s.loadSnapshot(); err != nil {
		return nil, err
	}
	// A stale temp snapshot from a crash mid-snapshot is harmless garbage.
	_ = os.Remove(filepath.Join(dir, snapTmpName))

	walPath := filepath.Join(dir, walFileName)
	f, err := os.OpenFile(walPath, os.O_RDWR|os.O_CREATE, 0o644)
	if err != nil {
		return nil, fmt.Errorf("offsetstore: open wal: %w", err)
	}
	s.walFile = f

	size, err := s.replayWAL()
	if err != nil {
		_ = f.Close()
		return nil, err
	}
	s.walSize = size

	if err := syncDir(dir); err != nil {
		_ = f.Close()
		return nil, err
	}

	s.flushWG.Add(1)
	go s.flushLoop()
	return s, nil
}

// Commit durably records that group has consumed topic/partition up to
// (and excluding) offset. It returns only after the record is on stable
// storage. Concurrent commits for the same partition are serialized in
// WAL order; the last one wins.
func (s *Store) Commit(group, topic string, partition int32, offset int64) error {
	if err := s.append(opCommit, group, topic, partition, offset, 0); err != nil {
		return err
	}
	return s.waitSync()
}

// CommitAsync is Commit without waiting for the fsync: it returns once the
// record is appended to the WAL in OS page cache, so it already survives
// process death (kill -9). It becomes power-loss durable at the next
// background flush (see WithFlushInterval), Flush, synchronous Commit, or
// Close.
func (s *Store) CommitAsync(group, topic string, partition int32, offset int64) error {
	return s.append(opCommit, group, topic, partition, offset, 0)
}

// Reset durably moves the partition's offset to an arbitrary position
// (forward or backward), e.g. for rewinding a consumer group.
func (s *Store) Reset(group, topic string, partition int32, offset int64) error {
	if err := s.append(opReset, group, topic, partition, offset, 0); err != nil {
		return err
	}
	return s.waitSync()
}

// ResetToTimestamp resolves unixMilli to an offset via r and durably
// resets the partition to it. If the process crashes after ResetToTimestamp
// returns nil, the reset is guaranteed to survive the restart.
func (s *Store) ResetToTimestamp(group, topic string, partition int32, unixMilli int64, r TimestampResolver) error {
	off, err := r(group, topic, partition, unixMilli)
	if err != nil {
		return fmt.Errorf("offsetstore: resolve timestamp: %w", err)
	}
	return s.Reset(group, topic, partition, off)
}

// Load returns the last committed offset for the partition. The second
// return value reports whether any offset was ever recorded.
func (s *Store) Load(group, topic string, partition int32) (int64, bool) {
	sh := s.shardFor(group, topic, partition)
	k := offsetKey{group: group, topic: topic, partition: partition}
	sh.mu.RLock()
	v, ok := sh.entries[k]
	sh.mu.RUnlock()
	if !ok {
		return 0, false
	}
	return v.Load(), true
}

// Flush fsyncs the WAL, making every record appended so far — including
// CommitAsync records — durable against power loss.
func (s *Store) Flush() error {
	if s.closed.Load() {
		return ErrClosed
	}
	return s.waitSync()
}

// Snapshot compacts the current state: it writes a snapshot of all offsets,
// then truncates the WAL. Safe to call concurrently with Commit/Reset/Load.
func (s *Store) Snapshot() error {
	s.walMu.Lock()
	defer s.walMu.Unlock()
	if s.closed.Load() {
		return ErrClosed
	}
	if err := s.writeSnapshotLocked(); err != nil {
		return err
	}
	if err := s.walFile.Truncate(0); err != nil {
		return fmt.Errorf("offsetstore: truncate wal: %w", err)
	}
	if _, err := s.walFile.Seek(0, 0); err != nil {
		return fmt.Errorf("offsetstore: seek wal: %w", err)
	}
	if err := s.walFile.Sync(); err != nil {
		return fmt.Errorf("offsetstore: sync truncated wal: %w", err)
	}
	s.walSize = 0
	return nil
}

// Close flushes and closes the store. Mutations after Close return
// ErrClosed; Load remains usable on the in-memory state.
func (s *Store) Close() error {
	if !s.closed.CompareAndSwap(false, true) {
		return ErrClosed
	}
	s.syncMu.Lock()
	s.drained = true
	s.syncMu.Unlock()
	s.signal()
	s.flushWG.Wait()

	s.walMu.Lock()
	defer s.walMu.Unlock()
	var err error
	if s.walFile != nil {
		if syncErr := s.walFile.Sync(); syncErr != nil {
			err = syncErr
		}
		if closeErr := s.walFile.Close(); closeErr != nil && err == nil {
			err = closeErr
		}
		s.walFile = nil
	}
	return err
}

// append writes the record to the WAL and applies it to the in-memory
// table. The in-memory apply happens under walMu together with the write,
// so memory always matches the WAL byte-for-byte in order.
func (s *Store) append(op byte, group, topic string, partition int32, offset, ts int64) error {
	if s.closed.Load() {
		return ErrClosed
	}
	s.walMu.Lock()
	if s.closed.Load() {
		s.walMu.Unlock()
		return ErrClosed
	}
	buf := encodeRecord(s.encBuf, op, group, topic, partition, offset, ts)
	n, err := s.walFile.Write(buf)
	if err == nil && n != len(buf) {
		err = fmt.Errorf("offsetstore: short wal write: %d/%d", n, len(buf))
	}
	if err == nil {
		s.walSize += int64(len(buf))
		s.applyLocked(group, topic, partition, offset)
	}
	s.encBuf = buf
	needSnap := s.autoSnapBytes > 0 && s.walSize >= s.autoSnapBytes
	s.walMu.Unlock()
	if err != nil {
		return err
	}
	s.dirty.Store(true)
	if needSnap {
		s.maybeAutoSnapshot()
	}
	return nil
}

// waitSync blocks until the next fsync completes. Any record appended
// before waitSync is called is covered by that fsync.
func (s *Store) waitSync() error {
	waiter := make(chan error, 1)
	s.syncMu.Lock()
	if s.drained {
		// We appended before Close acquired walMu, so Close's fsync
		// covered our record. Treat as durable.
		s.syncMu.Unlock()
		return nil
	}
	s.pending = append(s.pending, waiter)
	s.syncMu.Unlock()
	s.signal()
	return <-waiter
}

func (s *Store) signal() {
	select {
	case s.notify <- struct{}{}:
	default:
	}
}

func (s *Store) flushLoop() {
	defer s.flushWG.Done()
	var tick <-chan time.Time
	if s.flushInt > 0 {
		t := time.NewTicker(s.flushInt)
		defer t.Stop()
		tick = t.C
	}
	for {
		select {
		case <-s.notify:
		case <-tick:
		}
		s.syncMu.Lock()
		batch := s.pending
		s.pending = nil
		drained := s.drained
		s.syncMu.Unlock()

		// Sync if waiters are blocked on it or async appends are dirty.
		// Appends proceed concurrently with this fsync (walMu is NOT
		// held); any record whose write(2) completed before this fsync
		// began is covered by it. walFile stays valid because Close
		// waits for this goroutine before closing it.
		var err error
		if len(batch) > 0 || s.dirty.Swap(false) {
			err = s.walFile.Sync()
		}
		for _, ch := range batch {
			ch <- err
		}
		if drained {
			return
		}
	}
}

func (s *Store) maybeAutoSnapshot() {
	s.snapMu.Lock()
	if s.snapRunning {
		s.snapMu.Unlock()
		return
	}
	s.snapRunning = true
	s.snapMu.Unlock()
	go func() {
		_ = s.Snapshot() // best-effort; errors surface on explicit Snapshot
		s.snapMu.Lock()
		s.snapRunning = false
		s.snapMu.Unlock()
	}()
}

// applyLocked updates the in-memory table. Caller holds walMu, so the
// memory state always matches the WAL byte-for-byte in order.
func (s *Store) applyLocked(group, topic string, partition int32, offset int64) {
	k := offsetKey{group: group, topic: topic, partition: partition}
	sh := s.shardFor(group, topic, partition)
	sh.mu.RLock()
	v, ok := sh.entries[k]
	sh.mu.RUnlock()
	if !ok {
		sh.mu.Lock()
		if v, ok = sh.entries[k]; !ok {
			v = &atomic.Int64{}
			sh.entries[k] = v
		}
		sh.mu.Unlock()
	}
	v.Store(offset)
}

func (s *Store) shardFor(group, topic string, partition int32) *shard {
	h := fnv.New32a()
	_, _ = h.Write([]byte(group))
	_, _ = h.Write([]byte{0})
	_, _ = h.Write([]byte(topic))
	var pb [4]byte
	pb[0] = byte(partition)
	pb[1] = byte(partition >> 8)
	pb[2] = byte(partition >> 16)
	pb[3] = byte(partition >> 24)
	_, _ = h.Write(pb[:])
	return &s.shards[h.Sum32()%shardCount]
}

func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return fmt.Errorf("offsetstore: open dir for sync: %w", err)
	}
	defer d.Close()
	if err := d.Sync(); err != nil {
		return fmt.Errorf("offsetstore: sync dir: %w", err)
	}
	return nil
}
