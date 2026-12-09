package intervallock

import (
	"context"
	"errors"
	"sort"
	"sync"
	"time"
)

var (
	// ErrClosed is returned by Acquire after the manager has been closed.
	ErrClosed = errors.New("intervallock: lock manager closed")
	// ErrDeadlock is returned to the newest waiter selected as a cycle victim.
	ErrDeadlock = errors.New("intervallock: deadlock cycle broken by aborting waiter")
	// ErrEmptyTxn is returned when a lock request has no transaction identity.
	ErrEmptyTxn = errors.New("intervallock: empty transaction id")
	// ErrInvalidMode is returned for an unsupported lock mode.
	ErrInvalidMode = errors.New("intervallock: invalid lock mode")
	// ErrNilLock is returned when releasing a nil lock.
	ErrNilLock = errors.New("intervallock: nil lock")
	// ErrLockNotActive is returned when a lock was already released or belongs
	// to another manager instance.
	ErrLockNotActive = errors.New("intervallock: lock is not active")
)

// Lock is a granted interval lease. Release it explicitly or release all
// leases for its transaction with Manager.ReleaseTxn.
type Lock struct {
	ID         uint64
	TxnID      string
	Range      Range
	Mode       Mode
	acquiredAt time.Time
}

// Request is one interval lock request used by AcquireMany.
type Request struct {
	Range Range
	Mode  Mode
}

// Stats is a point-in-time snapshot of lock table activity.
type Stats struct {
	ActiveLocks     uint64
	WaitingWaiters  uint64
	TotalGranted    uint64
	TotalReleased   uint64
	DeadlocksBroken uint64
}

type waiterState uint8

const (
	waiterQueued waiterState = iota
	waiterGranted
	waiterCanceled
	waiterDeadlocked
	waiterClosed
)

type acquireResult struct {
	lock *Lock
	err  error
}

type waiter struct {
	id    uint64
	seq   uint64
	txnID string
	r     Range
	mode  Mode
	state waiterState
	ch    chan acquireResult
}

// Manager is a mutex-protected interval conflict index and multi-transaction
// wait queue. Every public operation is safe for concurrent use.
type Manager struct {
	mu sync.Mutex

	nextLockID uint64
	nextWaitID uint64
	nextSeq    uint64
	closed     bool

	index           *intervalIndex
	active          map[uint64]*Lock
	txnLocks        map[string]map[uint64]*Lock
	queue           []*waiter
	totalGranted    uint64
	totalReleased   uint64
	deadlocksBroken uint64
}

// NewManager creates an empty lock table.
func NewManager() *Manager {
	return &Manager{
		index:    newIntervalIndex(),
		active:   make(map[uint64]*Lock),
		txnLocks: make(map[string]map[uint64]*Lock),
	}
}

// Acquire requests a lock and blocks until it is granted, the context is
// canceled, or the deadlock breaker selects this request as a victim. A
// transaction may hold multiple overlapping or disjoint leases; its own
// leases never conflict with its new request.
func (m *Manager) Acquire(ctx context.Context, txnID string, r Range, mode Mode) (*Lock, error) {
	if ctx == nil {
		ctx = context.Background()
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if txnID == "" {
		return nil, ErrEmptyTxn
	}
	if !r.Valid() {
		return nil, ErrInvalidRange
	}
	if !mode.Valid() {
		return nil, ErrInvalidMode
	}

	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return nil, ErrClosed
	}
	w := &waiter{
		id:    m.nextWaitID + 1,
		seq:   m.nextSeq + 1,
		txnID: txnID,
		r:     r,
		mode:  mode,
		state: waiterQueued,
		ch:    make(chan acquireResult, 1),
	}
	m.nextWaitID++
	m.nextSeq++
	m.queue = append(m.queue, w)
	m.pumpLocked()
	m.mu.Unlock()

	select {
	case result := <-w.ch:
		return result.lock, result.err
	case <-ctx.Done():
		m.cancelWaiter(w)
		select {
		case result := <-w.ch:
			return result.lock, result.err
		default:
			return nil, ctx.Err()
		}
	}
}

// AcquireMany acquires all requests in deterministic range order. On failure
// it releases every lease acquired by this call. Sorting gives batch callers
// a consistent lock acquisition order and avoids ordinary multi-lock cycles.
func (m *Manager) AcquireMany(ctx context.Context, txnID string, requests []Request) ([]*Lock, error) {
	ordered := append([]Request(nil), requests...)
	sort.SliceStable(ordered, func(i, j int) bool {
		return CompareRange(ordered[i].Range, ordered[j].Range) < 0
	})

	acquired := make([]*Lock, 0, len(ordered))
	for _, request := range ordered {
		lock, err := m.Acquire(ctx, txnID, request.Range, request.Mode)
		if err != nil {
			for _, acquiredLock := range acquired {
				_ = m.Release(acquiredLock)
			}
			return nil, err
		}
		acquired = append(acquired, lock)
	}
	return acquired, nil
}

// Release returns one granted lease to the conflict index and wakes waiters.
func (m *Manager) Release(lock *Lock) error {
	if lock == nil {
		return ErrNilLock
	}
	m.mu.Lock()
	defer m.mu.Unlock()

	current, ok := m.active[lock.ID]
	if !ok || current != lock {
		return ErrLockNotActive
	}
	m.removeLockLocked(current)
	m.pumpLocked()
	return nil
}

// ReleaseTxn atomically removes all leases held by a transaction and pumps
// the wait queue once. It is the normal commit/rollback cleanup path.
func (m *Manager) ReleaseTxn(txnID string) int {
	m.mu.Lock()
	defer m.mu.Unlock()

	held := m.txnLocks[txnID]
	count := 0
	for id, lock := range held {
		delete(m.active, id)
		m.index.remove(lock)
		count++
	}
	delete(m.txnLocks, txnID)
	if count > 0 {
		m.totalReleased += uint64(count)
	}
	m.pumpLocked()
	return count
}

// Close rejects new acquisitions and resolves queued waiters with ErrClosed.
// Active leases are left for the caller to release.
func (m *Manager) Close() error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return nil
	}
	m.closed = true
	for _, w := range m.queue {
		if w.state == waiterQueued {
			w.state = waiterClosed
			select {
			case w.ch <- acquireResult{err: ErrClosed}:
			default:
			}
		}
	}
	m.queue = nil
	return nil
}

// Stats returns a consistent snapshot of lock table counters.
func (m *Manager) Stats() Stats {
	m.mu.Lock()
	defer m.mu.Unlock()
	return Stats{
		ActiveLocks:     uint64(len(m.active)),
		WaitingWaiters:  uint64(len(m.queue)),
		TotalGranted:    m.totalGranted,
		TotalReleased:   m.totalReleased,
		DeadlocksBroken: m.deadlocksBroken,
	}
}

func (m *Manager) cancelWaiter(w *waiter) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if w.state != waiterQueued {
		return
	}
	m.removeWaiterLocked(w)
	w.state = waiterCanceled
	m.pumpLocked()
}

func (m *Manager) pumpLocked() {
	for {
		granted := m.pumpQueueOnceLocked()
		victim := m.breakDeadlockLocked()
		if victim == nil && !granted {
			return
		}
	}
}

func (m *Manager) pumpQueueOnceLocked() bool {
	grantedAny := false
	for i := 0; i < len(m.queue); {
		w := m.queue[i]
		if w.state != waiterQueued {
			m.queue = append(m.queue[:i], m.queue[i+1:]...)
			continue
		}
		if !m.canGrantLocked(w) {
			i++
			continue
		}

		lock := m.grantWaiterLocked(w)
		w.state = waiterGranted
		m.queue = append(m.queue[:i], m.queue[i+1:]...)
		w.ch <- acquireResult{lock: lock}
		grantedAny = true
	}
	return grantedAny
}

func (m *Manager) canGrantLocked(w *waiter) bool {
	compatible := true
	m.index.query(w.r, func(held *Lock) {
		if !compatible || held.TxnID == w.txnID {
			return
		}
		if ModesConflict(w.mode, held.Mode) {
			compatible = false
		}
	})
	return compatible
}

func (m *Manager) grantWaiterLocked(w *waiter) *Lock {
	m.nextLockID++
	lock := &Lock{
		ID:         m.nextLockID,
		TxnID:      w.txnID,
		Range:      w.r,
		Mode:       w.mode,
		acquiredAt: time.Now(),
	}
	m.active[lock.ID] = lock
	if m.txnLocks[w.txnID] == nil {
		m.txnLocks[w.txnID] = make(map[uint64]*Lock)
	}
	m.txnLocks[w.txnID][lock.ID] = lock
	m.index.insert(lock)
	m.totalGranted++
	return lock
}

func (m *Manager) removeLockLocked(lock *Lock) {
	delete(m.active, lock.ID)
	if held := m.txnLocks[lock.TxnID]; held != nil {
		delete(held, lock.ID)
		if len(held) == 0 {
			delete(m.txnLocks, lock.TxnID)
		}
	}
	m.index.remove(lock)
	m.totalReleased++
}

func (m *Manager) removeWaiterLocked(target *waiter) {
	for i, w := range m.queue {
		if w == target {
			m.queue = append(m.queue[:i], m.queue[i+1:]...)
			return
		}
	}
}

// breakDeadlockLocked builds the wait-for graph and aborts the most recently
// enqueued waiter in a cycle. One abort removes an edge and lets the normal
// queue pump wake the remaining transactions.
func (m *Manager) breakDeadlockLocked() *waiter {
	waitersByTxn := make(map[string][]*waiter)
	for _, w := range m.queue {
		if w.state == waiterQueued {
			waitersByTxn[w.txnID] = append(waitersByTxn[w.txnID], w)
		}
	}
	if len(waitersByTxn) == 0 {
		return nil
	}

	edges := make(map[string]map[string]struct{})
	for _, waiters := range waitersByTxn {
		for _, w := range waiters {
			m.index.query(w.r, func(held *Lock) {
				if held.TxnID == w.txnID || !ModesConflict(w.mode, held.Mode) {
					return
				}
				if edges[w.txnID] == nil {
					edges[w.txnID] = make(map[string]struct{})
				}
				edges[w.txnID][held.TxnID] = struct{}{}
			})
		}
	}

	const (
		colorWhite = iota
		colorGray
		colorBlack
	)
	color := make(map[string]uint8)
	stack := make([]string, 0)
	var cycle []string

	var visit func(string) bool
	visit = func(txnID string) bool {
		color[txnID] = colorGray
		stack = append(stack, txnID)
		for next := range edges[txnID] {
			switch color[next] {
			case colorWhite:
				if visit(next) {
					return true
				}
			case colorGray:
				start := 0
				for stack[start] != next {
					start++
				}
				cycle = append(append([]string{}, stack[start:]...), next)
				return true
			}
		}
		stack = stack[:len(stack)-1]
		color[txnID] = colorBlack
		return false
	}

	for txnID := range waitersByTxn {
		if color[txnID] == colorWhite && visit(txnID) {
			break
		}
	}
	if cycle == nil {
		return nil
	}

	var victim *waiter
	seen := make(map[string]struct{})
	for _, txnID := range cycle {
		if _, ok := seen[txnID]; ok {
			continue
		}
		seen[txnID] = struct{}{}
		for _, w := range waitersByTxn[txnID] {
			if victim == nil || w.seq > victim.seq {
				victim = w
			}
		}
	}
	if victim == nil {
		return nil
	}

	victim.state = waiterDeadlocked
	m.removeWaiterLocked(victim)
	m.deadlocksBroken++
	select {
	case victim.ch <- acquireResult{err: ErrDeadlock}:
	default:
	}
	return victim
}
