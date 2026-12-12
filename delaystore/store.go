// Package delaystore provides a persistent, embeddable delayed-task store
// for distributed schedulers. Tasks are durably logged to a WAL before
// becoming visible in memory, delivered at most once across restarts, and
// scanned in O(expired) time via a min-heap regardless of total task count.
package delaystore

import (
	"bufio"
	"container/heap"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

var (
	// ErrClosed is returned by operations on a closed store.
	ErrClosed = errors.New("delaystore: store is closed")
	// ErrEmptyID is returned when adding a task without an ID.
	ErrEmptyID = errors.New("delaystore: task ID is empty")
	// ErrIDTooLong is returned when a task ID exceeds 65535 bytes.
	ErrIDTooLong = errors.New("delaystore: task ID too long")
	// ErrDuplicateID is returned when adding a task whose ID is already active.
	ErrDuplicateID = errors.New("delaystore: duplicate task ID")
)

// Task is a delayed job handed to the scheduler's DeliverFunc when due.
type Task struct {
	ID      string
	Due     time.Time
	Payload []byte
}

// DeliverFunc is invoked by Advance once per newly expired task. It runs
// after the delivery has been durably recorded, so a crash before or during
// the call never causes a second delivery after restart (at-most-once).
type DeliverFunc func(Task)

// Options tunes durability and compaction behavior. The zero value is valid.
type Options struct {
	// SyncEveryWrite fsyncs the WAL on every Add/Cancel/Advance batch.
	// Default false: writes are flushed to the kernel immediately (survives
	// process restart) and fsynced by a background flusher every
	// SyncInterval (survives OS/power failure within that window).
	SyncEveryWrite bool
	// SyncInterval is the background fsync cadence. Default 100ms.
	SyncInterval time.Duration
	// SnapshotThreshold triggers WAL compaction into a snapshot after this
	// many records. Default 1<<20.
	SnapshotThreshold int
}

// Stats reports runtime counters.
type Stats struct {
	Active         int    // tasks currently scheduled
	Delivered      uint64 // tasks delivered since Open
	Cancelled      uint64 // tasks cancelled since Open
	ClockRollbacks uint64 // wall-clock rollback events detected since Open
}

// Store is a persistent delayed-task store. All methods are safe for
// concurrent use.
type Store struct {
	dir  string
	opts Options

	mu       sync.Mutex
	heap     taskHeap
	index    map[string]*entry
	wal      *walWriter
	gen      int
	walRecs  int
	lastAdv  time.Time
	lastTick time.Time
	stats    Stats

	syncStop chan struct{}
	syncDone chan struct{}
	closed   bool
}

// Open creates or recovers a store rooted at dir. Recovery replays the last
// snapshot and the current WAL segment; tasks whose due time already passed
// (e.g. the process was down across multiple scheduling windows) are not
// lost — the first Advance with the current time delivers all of them.
func Open(dir string, opts *Options) (*Store, error) {
	o := Options{SyncInterval: 100 * time.Millisecond, SnapshotThreshold: 1 << 20}
	if opts != nil {
		o = *opts
		if o.SyncInterval <= 0 {
			o.SyncInterval = 100 * time.Millisecond
		}
		if o.SnapshotThreshold <= 0 {
			o.SnapshotThreshold = 1 << 20
		}
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}

	s := &Store{
		dir:      dir,
		opts:     o,
		index:    make(map[string]*entry),
		syncStop: make(chan struct{}),
		syncDone: make(chan struct{}),
	}

	gen, err := readManifest(dir)
	if err != nil {
		return nil, err
	}
	s.gen = gen

	var lastTick int64
	apply := func(rec record) error {
		switch rec.op {
		case opAdd:
			s.applyAdd(rec.id, rec.due, rec.payload)
		case opCancel, opDeliver:
			s.applyRemove(rec.id)
		case opTick:
			if rec.tick > lastTick {
				lastTick = rec.tick
			}
		}
		return nil
	}
	if err := replayWAL(snapshotPath(dir, gen), apply); err != nil {
		return nil, fmt.Errorf("delaystore: replay snapshot: %w", err)
	}
	if err := replayWAL(walPath(dir, gen), apply); err != nil {
		return nil, fmt.Errorf("delaystore: replay wal: %w", err)
	}

	// A persisted tick newer than the current wall clock means the clock
	// moved backwards across the restart. Scheduling stays correct because
	// the heap is keyed by absolute due time; we only surface the event.
	if lastTick > 0 && time.Unix(0, lastTick).After(time.Now()) {
		s.stats.ClockRollbacks++
	}

	wal, err := openWAL(walPath(dir, gen))
	if err != nil {
		return nil, err
	}
	s.wal = wal
	s.removeStaleFiles()

	go s.syncLoop()
	return s, nil
}

// Add durably enqueues a task. The WAL record is flushed to the kernel
// before the task becomes visible, so an acknowledged Add survives restart.
func (s *Store) Add(t Task) error {
	if t.ID == "" {
		return ErrEmptyID
	}
	if len(t.ID) > maxIDLen-1 {
		return ErrIDTooLong
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return ErrClosed
	}
	if _, ok := s.index[t.ID]; ok {
		return ErrDuplicateID
	}
	due := t.Due.UnixNano()
	if err := s.wal.appendAdd(t.ID, due, t.Payload); err != nil {
		return err
	}
	if err := s.flushLocked(); err != nil {
		return err
	}
	s.walRecs++
	s.applyAdd(t.ID, due, append([]byte(nil), t.Payload...))
	s.maybeCompactLocked()
	return nil
}

// Cancel removes a pending task. It reports whether the task existed.
// Cancellation is durable before returning; a cancelled task never fires.
func (s *Store) Cancel(id string) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return false, ErrClosed
	}
	e, ok := s.index[id]
	if !ok {
		return false, nil
	}
	if err := s.wal.appendCancel(id); err != nil {
		return false, err
	}
	if err := s.flushLocked(); err != nil {
		return false, err
	}
	s.walRecs++
	e.cancelled = true // lazy heap removal; popped and skipped later
	delete(s.index, id)
	s.stats.Cancelled++
	s.maybeCompactLocked()
	return true, nil
}

// Advance delivers every task with Due <= now exactly once and returns how
// many were delivered. Delivery records are durably logged before deliver
// is invoked, so a task is never delivered again after a restart. Call it
// periodically (e.g. every scheduling tick) and immediately after Open to
// backfill tasks that expired while the process was down.
//
// Cost is proportional to the number of expired tasks, independent of the
// total number of scheduled tasks. A wall-clock rollback (now earlier than
// a previous call) is detected, counted in Stats.ClockRollbacks, and is
// otherwise harmless: nothing fires early and nothing is skipped.
func (s *Store) Advance(now time.Time, deliver DeliverFunc) (int, error) {
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return 0, ErrClosed
	}
	if !s.lastAdv.IsZero() && now.Before(s.lastAdv) {
		s.stats.ClockRollbacks++
	}
	s.lastAdv = now

	cutoff := now.UnixNano()
	var due []*entry
	for s.heap.Len() > 0 {
		top := s.heap[0]
		if top.cancelled {
			heap.Pop(&s.heap)
			continue
		}
		if top.due > cutoff {
			break
		}
		heap.Pop(&s.heap)
		delete(s.index, top.id)
		due = append(due, top)
	}

	if len(due) > 0 {
		for _, e := range due {
			if err := s.wal.appendDeliver(e.id); err != nil {
				s.mu.Unlock()
				return 0, err
			}
		}
		if err := s.flushLocked(); err != nil {
			s.mu.Unlock()
			return 0, err
		}
		s.walRecs += len(due)
		s.stats.Delivered += uint64(len(due))
	}

	// Persist a wall-clock tick at most once per second so a rollback
	// spanning a restart can be detected during recovery.
	if now.Sub(s.lastTick) >= time.Second {
		if err := s.wal.appendTick(now.UnixNano()); err != nil {
			s.mu.Unlock()
			return 0, err
		}
		if err := s.flushLocked(); err != nil {
			s.mu.Unlock()
			return 0, err
		}
		s.walRecs++
		s.lastTick = now
	}

	s.maybeCompactLocked()
	s.mu.Unlock()

	if deliver != nil {
		for _, e := range due {
			deliver(Task{ID: e.id, Due: time.Unix(0, e.due), Payload: e.payload})
		}
	}
	return len(due), nil
}

// NextDue returns the due time of the earliest pending task, so the caller
// can sleep until the next Advance is needed.
func (s *Store) NextDue() (time.Time, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for s.heap.Len() > 0 {
		top := s.heap[0]
		if top.cancelled {
			heap.Pop(&s.heap)
			continue
		}
		return time.Unix(0, top.due), true
	}
	return time.Time{}, false
}

// Stats returns a snapshot of runtime counters.
func (s *Store) Stats() Stats {
	s.mu.Lock()
	defer s.mu.Unlock()
	st := s.stats
	st.Active = len(s.index)
	return st
}

// Close flushes and fsyncs the WAL and stops the background flusher.
func (s *Store) Close() error {
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return nil
	}
	s.closed = true
	err := s.wal.sync()
	cerr := s.wal.close()
	s.mu.Unlock()

	close(s.syncStop)
	<-s.syncDone

	if err != nil {
		return err
	}
	return cerr
}

func (s *Store) applyAdd(id string, due int64, payload []byte) {
	if old, ok := s.index[id]; ok {
		old.cancelled = true // replaced; drop the stale heap node lazily
	}
	e := &entry{id: id, due: due, payload: payload}
	heap.Push(&s.heap, e)
	s.index[id] = e
}

func (s *Store) applyRemove(id string) {
	if e, ok := s.index[id]; ok {
		e.cancelled = true
		delete(s.index, id)
	}
}

// flushLocked pushes buffered WAL bytes to the kernel, and optionally fsyncs.
func (s *Store) flushLocked() error {
	if err := s.wal.flush(); err != nil {
		return err
	}
	if s.opts.SyncEveryWrite {
		return s.wal.f.Sync()
	}
	return nil
}

func (s *Store) syncLoop() {
	defer close(s.syncDone)
	t := time.NewTicker(s.opts.SyncInterval)
	defer t.Stop()
	for {
		select {
		case <-s.syncStop:
			return
		case <-t.C:
			s.mu.Lock()
			if !s.closed {
				_ = s.wal.sync()
			}
			s.mu.Unlock()
		}
	}
}

// maybeCompactLocked rewrites live state into a new snapshot generation once
// the WAL grows past the threshold, bounding recovery replay time.
func (s *Store) maybeCompactLocked() {
	if s.walRecs < s.opts.SnapshotThreshold {
		return
	}
	_ = s.compactLocked() // keep serving on the old generation if it fails
}

func (s *Store) compactLocked() error {
	newGen := s.gen + 1
	tmp := snapshotPath(s.dir, newGen) + ".tmp"
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	w := &walWriter{f: f, w: bufio.NewWriterSize(f, 1<<20)}
	for _, e := range s.index {
		if err := w.appendAdd(e.id, e.due, e.payload); err != nil {
			_ = f.Close()
			return err
		}
	}
	if err := w.appendTick(time.Now().UnixNano()); err != nil {
		_ = f.Close()
		return err
	}
	if err := w.sync(); err != nil {
		_ = f.Close()
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmp, snapshotPath(s.dir, newGen)); err != nil {
		return err
	}
	if err := writeManifest(s.dir, newGen); err != nil {
		return err
	}

	oldWal, oldSnap := walPath(s.dir, s.gen), snapshotPath(s.dir, s.gen)
	_ = s.wal.close()
	wal, err := openWAL(walPath(s.dir, newGen))
	if err != nil {
		return err
	}
	s.wal = wal
	s.gen = newGen
	s.walRecs = 0
	_ = os.Remove(oldWal)
	_ = os.Remove(oldSnap)
	return nil
}

// removeStaleFiles deletes segments and temp files from other generations,
// e.g. leftovers of an interrupted compaction.
func (s *Store) removeStaleFiles() {
	entries, err := os.ReadDir(s.dir)
	if err != nil {
		return
	}
	keepWal := filepath.Base(walPath(s.dir, s.gen))
	keepSnap := filepath.Base(snapshotPath(s.dir, s.gen))
	for _, e := range entries {
		name := e.Name()
		if name == keepWal || name == keepSnap || name == "MANIFEST" {
			continue
		}
		if strings.HasSuffix(name, ".tmp") ||
			(strings.HasPrefix(name, "wal-") && strings.HasSuffix(name, ".log")) ||
			(strings.HasPrefix(name, "snapshot-") && strings.HasSuffix(name, ".bin")) {
			_ = os.Remove(filepath.Join(s.dir, name))
		}
	}
}

func walPath(dir string, gen int) string {
	return filepath.Join(dir, fmt.Sprintf("wal-%06d.log", gen))
}

func snapshotPath(dir string, gen int) string {
	return filepath.Join(dir, fmt.Sprintf("snapshot-%06d.bin", gen))
}

func readManifest(dir string) (int, error) {
	b, err := os.ReadFile(filepath.Join(dir, "MANIFEST"))
	if errors.Is(err, os.ErrNotExist) {
		return 0, nil
	}
	if err != nil {
		return 0, err
	}
	gen, err := strconv.Atoi(strings.TrimSpace(string(b)))
	if err != nil {
		return 0, fmt.Errorf("delaystore: bad MANIFEST: %w", err)
	}
	return gen, nil
}

func writeManifest(dir string, gen int) error {
	tmp := filepath.Join(dir, "MANIFEST.tmp")
	if err := os.WriteFile(tmp, []byte(strconv.Itoa(gen)), 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, filepath.Join(dir, "MANIFEST"))
}
