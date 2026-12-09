package backupguard

import (
	"fmt"
	"math"
	"sync"
	"sync/atomic"
)

// CursorID uniquely identifies a backup retention cursor.
type CursorID string

// Cursor is the mutable retention position for one backup. Its checkpoint is
// published atomically and may be read by cleanup without taking the registry
// lock.
type Cursor struct {
	id         CursorID
	checkpoint atomic.Pointer[Checkpoint]
}

// ID returns the cursor identifier.
func (c *Cursor) ID() CursorID {
	return c.id
}

// Checkpoint returns the latest confirmed checkpoint.
func (c *Cursor) Checkpoint() Checkpoint {
	if pointer := c.checkpoint.Load(); pointer != nil {
		return *pointer
	}
	return Checkpoint{}
}

// ConfirmedThrough returns the highest contiguous segment sequence confirmed
// by this cursor.
func (c *Cursor) ConfirmedThrough() uint64 {
	return c.Checkpoint().LastSeq
}

// Confirm advances the cursor by exactly one contiguous segment checkpoint.
// The strict step prevents a buggy caller from skipping an unconfirmed range.
func (c *Cursor) Confirm(checkpoint Checkpoint) error {
	if err := checkpoint.Validate(); err != nil {
		return err
	}
	old := c.Checkpoint()
	if checkpoint.LastSeq != old.LastSeq+1 || checkpoint.NextSeq != old.NextSeq+1 {
		return fmt.Errorf("%w: cursor %q is at last_seq=%d, next_seq=%d; cannot confirm last_seq=%d",
			ErrCheckpointGap, c.id, old.LastSeq, old.NextSeq, checkpoint.LastSeq)
	}
	c.checkpoint.Store(&checkpoint)
	return nil
}

// RegistrationLock is a non-blocking, keyed-session lock. It is the explicit
// registration gate used by BackupManager to prevent two live backup sessions
// for the same cursor ID.
type RegistrationLock struct {
	mu sync.Mutex
}

// NewRegistrationLock creates an unlocked registration lock.
func NewRegistrationLock() *RegistrationLock {
	return &RegistrationLock{}
}

// TryLock attempts to acquire the lock without waiting.
func (l *RegistrationLock) TryLock() bool {
	return l.mu.TryLock()
}

// Lock acquires the lock, blocking until it is available.
func (l *RegistrationLock) Lock() {
	l.mu.Lock()
}

// Unlock releases the lock.
func (l *RegistrationLock) Unlock() {
	l.mu.Unlock()
}

// Registry is the retention fence for all active backup cursors.
//
// The registry mutex is also the registration/truncation barrier: a truncation
// batch holds the read lock while computing its fence and deleting segments,
// while registration or unregistration takes the write lock. Cursor checkpoint
// advancement uses an atomic pointer and does not take this mutex.
type Registry struct {
	mu      sync.RWMutex
	cursors map[CursorID]*Cursor
}

// NewRegistry creates an empty retention registry.
func NewRegistry() *Registry {
	return &Registry{cursors: make(map[CursorID]*Cursor)}
}

// Register inserts a new cursor with its initial checkpoint.
func (r *Registry) Register(id CursorID, checkpoint Checkpoint) (*Cursor, error) {
	if err := checkpoint.Validate(); err != nil {
		return nil, err
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	if _, exists := r.cursors[id]; exists {
		return nil, fmt.Errorf("%w: %q", ErrCursorExists, id)
	}
	cursor := newCursor(id, checkpoint)
	r.cursors[id] = cursor
	return cursor, nil
}

// TryRegister is the non-blocking registration entry point. It returns
// ErrRegistrationBusy if the registry barrier is currently held by a
// truncation batch or another registration. A caller can retry; it never blocks
// a writer or backup data path.
func (r *Registry) TryRegister(id CursorID, checkpoint Checkpoint) (*Cursor, error) {
	if err := checkpoint.Validate(); err != nil {
		return nil, err
	}
	if !r.mu.TryLock() {
		return nil, ErrRegistrationBusy
	}
	defer r.mu.Unlock()
	if existing, exists := r.cursors[id]; exists {
		return existing, fmt.Errorf("%w: %q", ErrCursorExists, id)
	}
	cursor := newCursor(id, checkpoint)
	r.cursors[id] = cursor
	return cursor, nil
}

// RegisterOrGet returns the existing cursor for id or registers a new one.
// The returned boolean is true when a new cursor was created.
func (r *Registry) RegisterOrGet(id CursorID, checkpoint Checkpoint) (*Cursor, bool, error) {
	if err := checkpoint.Validate(); err != nil {
		return nil, false, err
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	if existing, exists := r.cursors[id]; exists {
		return existing, false, nil
	}
	cursor := newCursor(id, checkpoint)
	r.cursors[id] = cursor
	return cursor, true, nil
}

// Get returns a registered cursor.
func (r *Registry) Get(id CursorID) (*Cursor, bool) {
	r.mu.RLock()
	defer r.mu.RUnlock()
	cursor, ok := r.cursors[id]
	return cursor, ok
}

// Unregister removes a cursor. It returns false if the ID was absent.
func (r *Registry) Unregister(id CursorID) bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	_, ok := r.cursors[id]
	delete(r.cursors, id)
	return ok
}

// Len returns the number of registered cursors.
func (r *Registry) Len() int {
	r.mu.RLock()
	defer r.mu.RUnlock()
	return len(r.cursors)
}

// SafeThrough returns the largest sequence that every registered cursor has
// confirmed. Segments with sequence <= SafeThrough are eligible for deletion.
// With no cursors, it returns zero so genesis segments remain protected until
// a backup cursor is registered.
func (r *Registry) SafeThrough() uint64 {
	r.mu.RLock()
	defer r.mu.RUnlock()
	return safeThroughLocked(r.cursors)
}

// Snapshot returns a copy of all current cursor checkpoints.
func (r *Registry) Snapshot() map[CursorID]Checkpoint {
	r.mu.RLock()
	defer r.mu.RUnlock()
	result := make(map[CursorID]Checkpoint, len(r.cursors))
	for id, cursor := range r.cursors {
		result[id] = cursor.Checkpoint()
	}
	return result
}

func newCursor(id CursorID, checkpoint Checkpoint) *Cursor {
	cursor := &Cursor{id: id}
	cursor.checkpoint.Store(&checkpoint)
	return cursor
}

func safeThroughLocked(cursors map[CursorID]*Cursor) uint64 {
	if len(cursors) == 0 {
		return 0
	}
	safe := uint64(math.MaxUint64)
	for _, cursor := range cursors {
		last := cursor.Checkpoint().LastSeq
		if last < safe {
			safe = last
		}
	}
	return safe
}
