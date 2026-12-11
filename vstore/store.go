package vstore

import (
	"errors"
	"sort"
	"sync"
	"time"
)

var (
	// ErrClosed is returned by operations on a closed store.
	ErrClosed = errors.New("vstore: store is closed")
	// ErrEntityNotFound is returned when resolving a conflict on an
	// unknown entity.
	ErrEntityNotFound = errors.New("vstore: entity not found")
	// ErrConflictNotFound is returned when the conflict ID is unknown.
	ErrConflictNotFound = errors.New("vstore: conflict not found")
	// ErrNotCausal is returned when a resolution clock does not dominate
	// both sides of the conflict.
	ErrNotCausal = errors.New("vstore: resolution clock does not dominate both conflict sides")
)

// Conflict records a detected concurrent merge. It is persisted in the WAL
// and therefore survives crash/restart cycles until resolved.
type Conflict struct {
	ID     uint64
	Entity string
	Local  Clock // local clock at detection time
	Remote Clock // remote snapshot that was concurrent with Local
}

// MergeResult describes the outcome of a Merge call.
type MergeResult struct {
	// Relation is the causal relation of the pre-merge local clock to the
	// remote snapshot.
	Relation Relation
	// Changed reports whether the local clock advanced.
	Changed bool
	// Conflict is non-nil when Relation is Concurrent; the mark is
	// persisted before Merge returns.
	Conflict *Conflict
}

type entry struct {
	clock     Clock
	conflicts map[uint64]Conflict
}

// Store is a persistent vector-clock store. All methods are safe for
// concurrent use by multiple goroutines.
type Store struct {
	mu       sync.Mutex
	w        *wal
	entities map[string]*entry
	seq      uint64
	scratch  []byte

	syncEveryWrite bool
	flushInterval  time.Duration

	stopCh   chan struct{}
	flushReq chan chan error
	wg       sync.WaitGroup
	closed   bool
}

// Option configures a Store.
type Option func(*Store)

// WithSyncEveryWrite makes every mutating operation fsync the WAL before
// returning, so acknowledged operations survive an immediate power loss.
// The default (false) uses group commit: a background flusher fsyncs at
// the configured interval, and Sync can be called for explicit barriers.
func WithSyncEveryWrite(enabled bool) Option {
	return func(s *Store) { s.syncEveryWrite = enabled }
}

// WithFlushInterval sets the group-commit fsync interval.
// Default is 5ms.
func WithFlushInterval(d time.Duration) Option {
	return func(s *Store) { s.flushInterval = d }
}

// Open opens (or creates) a store rooted at dir. Any torn tail left by a
// crash is truncated; all intact records are replayed, restoring the exact
// causal state (clocks and conflict marks) as of the last durable record.
func Open(dir string, opts ...Option) (*Store, error) {
	s := &Store{
		entities:      make(map[string]*entry),
		flushInterval: 5 * time.Millisecond,
		stopCh:        make(chan struct{}),
	}
	for _, o := range opts {
		o(s)
	}
	w, err := openWAL(dir, s.replayRecord)
	if err != nil {
		return nil, err
	}
	s.w = w
	if !s.syncEveryWrite {
		s.flushReq = make(chan chan error)
		s.wg.Add(1)
		go s.flushLoop()
	}
	return s, nil
}

func (s *Store) replayRecord(payload []byte) error {
	d := &decoder{b: payload}
	op := d.uint8()
	seq := d.uint64()
	switch op {
	case opAdvance:
		entity := d.str()
		node := d.str()
		val := d.uint64()
		if d.err != nil {
			return d.err
		}
		e := s.entity(entity)
		e.clock.setMax(node, val)
	case opMerge:
		entity := d.str()
		c := d.clock()
		if d.err != nil {
			return d.err
		}
		s.entity(entity).clock.Merge(c)
	case opConflict:
		entity := d.str()
		id := d.uint64()
		local := d.clock()
		remote := d.clock()
		if d.err != nil {
			return d.err
		}
		s.entity(entity).conflicts[id] = Conflict{
			ID: id, Entity: entity, Local: local, Remote: remote,
		}
	case opResolve:
		entity := d.str()
		id := d.uint64()
		c := d.clock()
		if d.err != nil {
			return d.err
		}
		if e, ok := s.entities[entity]; ok {
			e.clock.Merge(c)
			delete(e.conflicts, id)
		}
	default:
		return errCorruptRecord
	}
	if seq > s.seq {
		s.seq = seq
	}
	return nil
}

func (s *Store) entity(name string) *entry {
	e, ok := s.entities[name]
	if !ok {
		e = &entry{conflicts: make(map[uint64]Conflict)}
		s.entities[name] = e
	}
	return e
}

// Advance increments the entity's counter for node, persists the delta, and
// returns the new counter value. Counters only ever increase.
func (s *Store) Advance(entity, node string) (uint64, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return 0, ErrClosed
	}
	e := s.entity(entity)
	val := e.clock.Inc(node)
	s.seq++
	s.scratch = encodeAdvanceRec(s.scratch[:0], s.seq, entity, node, val)
	s.w.append(s.scratch)
	if err := s.flushIfNeeded(); err != nil {
		return 0, err
	}
	return val, nil
}

// Merge folds a remote causal snapshot into the entity's local clock by
// component-wise maximum. If the two clocks are concurrent, a Conflict mark
// is persisted before Merge returns. The remote clock is only read, never
// retained or mutated.
func (s *Store) Merge(entity string, remote Clock) (MergeResult, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return MergeResult{}, ErrClosed
	}
	e := s.entity(entity)
	rel := e.clock.Compare(remote)
	var before Clock
	if rel == Concurrent {
		before = e.clock.Copy()
	}
	changed := e.clock.Merge(remote)
	res := MergeResult{Relation: rel, Changed: changed}

	if rel == Concurrent {
		id := conflictID(entity, remote)
		c, ok := e.conflicts[id]
		if !ok {
			c = Conflict{ID: id, Entity: entity, Local: before, Remote: remote.Copy()}
			e.conflicts[id] = c
			s.seq++
			s.scratch = encodeConflictRec(s.scratch[:0], s.seq, c)
			s.w.append(s.scratch)
		}
		cc := c
		res.Conflict = &cc
	}
	if changed {
		s.seq++
		s.scratch = encodeMergeRec(s.scratch[:0], s.seq, entity, remote)
		s.w.append(s.scratch)
	}
	if res.Conflict != nil || changed {
		if err := s.flushIfNeeded(); err != nil {
			return MergeResult{}, err
		}
	}
	return res, nil
}

// Resolve clears a conflict mark after the caller merges both sides into a
// clock that causally dominates them. The resolution is persisted and the
// entity clock advances to at least merged.
func (s *Store) Resolve(entity string, id uint64, merged Clock) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return ErrClosed
	}
	e, ok := s.entities[entity]
	if !ok {
		return ErrEntityNotFound
	}
	c, ok := e.conflicts[id]
	if !ok {
		return ErrConflictNotFound
	}
	if r := merged.Compare(c.Local); r == Dominated || r == Concurrent {
		return ErrNotCausal
	}
	if r := merged.Compare(c.Remote); r == Dominated || r == Concurrent {
		return ErrNotCausal
	}
	e.clock.Merge(merged)
	delete(e.conflicts, id)
	s.seq++
	s.scratch = encodeResolveRec(s.scratch[:0], s.seq, entity, id, e.clock)
	s.w.append(s.scratch)
	return s.flushIfNeeded()
}

// Get returns a copy of the entity's current clock.
func (s *Store) Get(entity string) (Clock, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	e, ok := s.entities[entity]
	if !ok {
		return Clock{}, false
	}
	return e.clock.Copy(), true
}

// Conflicts returns the entity's unresolved conflict marks, sorted by ID.
func (s *Store) Conflicts(entity string) []Conflict {
	s.mu.Lock()
	defer s.mu.Unlock()
	e, ok := s.entities[entity]
	if !ok {
		return nil
	}
	out := make([]Conflict, 0, len(e.conflicts))
	for _, c := range e.conflicts {
		out = append(out, c)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out
}

// Snapshot returns a copy of every entity clock.
func (s *Store) Snapshot() map[string]Clock {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make(map[string]Clock, len(s.entities))
	for name, e := range s.entities {
		out[name] = e.clock.Copy()
	}
	return out
}

// Seq returns the store-wide monotonic sequence number.
func (s *Store) Seq() uint64 {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.seq
}

// Sync fsyncs every record appended so far. After Sync returns nil, all
// previously acknowledged operations survive a power failure.
func (s *Store) Sync() error {
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return ErrClosed
	}
	syncEvery := s.syncEveryWrite
	s.mu.Unlock()
	if syncEvery {
		return nil // every acknowledged op is already durable
	}
	resp := make(chan error, 1)
	select {
	case s.flushReq <- resp:
		return <-resp
	case <-s.stopCh:
		return ErrClosed
	}
}

// Close stops the background flusher, fsyncs all buffered records and
// releases the directory lock.
func (s *Store) Close() error {
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return nil
	}
	s.closed = true
	s.mu.Unlock()

	close(s.stopCh)
	s.wg.Wait()

	// The flusher has stopped; perform the final flush directly.
	flushErr := s.w.writeAndSync(s.w.swap())
	closeErr := s.w.close()
	if flushErr != nil {
		return flushErr
	}
	return closeErr
}

// flushPending swaps the active WAL buffer and writes it out. Only the
// flushLoop goroutine (or Close, after the flusher stops) calls this in
// group-commit mode, which preserves on-disk record order.
func (s *Store) flushPending() error {
	s.mu.Lock()
	buf := s.w.swap()
	s.mu.Unlock()
	return s.w.writeAndSync(buf)
}

func (s *Store) flushLoop() {
	defer s.wg.Done()
	t := time.NewTicker(s.flushInterval)
	defer t.Stop()
	for {
		select {
		case <-s.stopCh:
			return
		case resp := <-s.flushReq:
			resp <- s.flushPending()
		case <-t.C:
			s.flushPending()
		}
	}
}

func (s *Store) flushIfNeeded() error {
	if s.syncEveryWrite {
		return s.w.flushActive()
	}
	return nil
}
