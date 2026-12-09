// Package lock implements a deadlock-aware shard lock manager for a
// single-machine cross-shard engine.
//
// Each shard has shared (read) and exclusive (write) locks, and a shared lock
// held by a transaction can be upgraded in place to exclusive. Every time a
// request has to wait the manager builds the current wait-for graph (WFG) and
// runs cycle detection immediately. As soon as a cycle exists it selects a
// victim and preempts that transaction's waiting request with ErrDeadlock.
// The transaction layer then rolls back (releasing its locks and undoing its
// writes), which breaks the cycle without any timeout-based waiting.
//
// All internal state is guarded by Manager.mu; waiters park on buffered
// channels and are completed exactly once. The manager is safe for concurrent
// use and for the Go race detector.
package lock

import (
	"context"
	"errors"
	"fmt"
	"math/rand"
	"sort"
	"sync"
	"time"

	"prescreen.local/ps-db91cd2230/wfg"
)

// TxnID identifies a transaction (one logical update, typically one goroutine).
type TxnID string

// ShardID identifies a partition/shard.
type ShardID string

// Mode is a lock mode.
type Mode uint8

const (
	// Shared is a read lock; multiple shared holders are allowed.
	Shared Mode = iota
	// Exclusive is a write lock; it conflicts with every other holder.
	Exclusive
)

// ErrDeadlock is returned to the preempted victim when a WFG cycle is broken.
// Use errors.Is to detect it; the concrete *DeadlockError carries the cycle.
var ErrDeadlock = errors.New("lock: wait-for graph cycle detected; victim preempted and must roll back")

// ErrAborted is returned when a transaction is explicitly aborted while waiting.
var ErrAborted = errors.New("lock: transaction aborted while waiting for a lock")

// DeadlockError describes the cycle that triggered preemption and the victim.
type DeadlockError struct {
	Cycle  []TxnID
	Victim TxnID
}

// Error implements error.
func (e *DeadlockError) Error() string {
	return fmt.Sprintf("lock: deadlock cycle %v detected; victim %s preempted", e.Cycle, e.Victim)
}

// Is makes errors.Is(err, ErrDeadlock) succeed for a *DeadlockError.
func (e *DeadlockError) Is(target error) bool {
	return target == ErrDeadlock
}

// VictimPolicy selects which cycle member is preempted.
type VictimPolicy int

const (
	// VictimLeastWork chooses the cycle member holding the fewest shard locks
	// (smallest rollback cost); ties go to the youngest transaction. This is the
	// default and keeps rollback work minimal.
	VictimLeastWork VictimPolicy = iota
	// VictimYoungest preempts the most recently registered cycle member.
	VictimYoungest
	// VictimOldest preempts the earliest registered cycle member.
	VictimOldest
	// VictimRandom picks a uniformly random cycle member.
	VictimRandom
)

// Stats is a point-in-time snapshot of manager counters.
type Stats struct {
	SharedAcquisitions    int64
	ExclusiveAcquisitions int64
	Upgrades              int64
	WaitRegistrations     int64
	CyclesDetected        int64
	VictimsPreempted      int64
	CanceledWaits         int64
	AbortedWaits          int64
}

// DeadlockEvent records one immediate preemption for observability/tests.
type DeadlockEvent struct {
	At     time.Time
	Cycle  []TxnID
	Victim TxnID
	Policy VictimPolicy
}

// Option configures a Manager.
type Option func(*Manager)

// WithVictimPolicy sets the victim selection policy (default VictimLeastWork).
func WithVictimPolicy(policy VictimPolicy) Option {
	return func(m *Manager) { m.policy = policy }
}

// WithRandomSeed seeds the VictimRandom policy RNG for reproducible tests.
func WithRandomSeed(seed int64) Option {
	return func(m *Manager) { m.rng = rand.New(rand.NewSource(seed)) }
}

// WithEventBuffer sets how many recent DeadlockEvents are retained (default 256;
// use 0 to disable the ring buffer).
func WithEventBuffer(n int) Option {
	return func(m *Manager) { m.eventsMax = n }
}

type txnInfo struct {
	id   TxnID
	born uint64
	held map[ShardID]struct{}
}

type hold struct {
	exclusive bool
	shared    int
}

type waiter struct {
	txn      TxnID
	shard    ShardID
	mode     Mode
	seq      uint64
	done     chan error
	resolved bool
	err      error
}

type shardState struct {
	holders map[TxnID]*hold
	queue   []*waiter
}

// Manager is a deadlock-aware shard lock manager.
type Manager struct {
	mu        sync.Mutex
	shards    map[ShardID]*shardState
	waiting   map[TxnID]*waiter
	info      map[TxnID]*txnInfo
	policy    VictimPolicy
	rng       *rand.Rand
	events    []DeadlockEvent
	eventsMax int
	stats     Stats
	nextTxn   uint64
	nextWait  uint64
}

// NewManager creates a lock manager with the given options.
func NewManager(opts ...Option) *Manager {
	m := &Manager{
		shards:    make(map[ShardID]*shardState),
		waiting:   make(map[TxnID]*waiter),
		info:      make(map[TxnID]*txnInfo),
		policy:    VictimLeastWork,
		rng:       rand.New(rand.NewSource(time.Now().UnixNano())),
		eventsMax: 256,
	}
	for _, opt := range opts {
		opt(m)
	}
	return m
}

// AcquireShared acquires a shared lock on shard for txn. Re-entrant shared
// acquisitions by the same txn are counted. It blocks until granted, until the
// context is canceled, or until the WFG detector preempts txn with
// ErrDeadlock.
func (m *Manager) AcquireShared(ctx context.Context, txn TxnID, shard ShardID) error {
	return m.acquire(ctx, txn, shard, Shared)
}

// AcquireExclusive acquires an exclusive lock on shard for txn. If txn already
// holds a shared lock on the shard this is an in-place upgrade; if it already
// holds the exclusive lock the call is idempotent.
func (m *Manager) AcquireExclusive(ctx context.Context, txn TxnID, shard ShardID) error {
	return m.acquire(ctx, txn, shard, Exclusive)
}

// Upgrade is an explicit alias for AcquireExclusive when the caller holds a
// shared lock on shard.
func (m *Manager) Upgrade(ctx context.Context, txn TxnID, shard ShardID) error {
	return m.AcquireExclusive(ctx, txn, shard)
}

// Release releases one lock hold of txn on shard: an exclusive hold is removed
// entirely; a shared acquisition decrements the shared count. Waiters on the
// shard are pumped afterwards.
func (m *Manager) Release(txn TxnID, shard ShardID) {
	m.mu.Lock()
	defer m.mu.Unlock()

	ss := m.shards[shard]
	if ss == nil {
		return
	}
	h := ss.holders[txn]
	if h == nil {
		return
	}
	if h.exclusive {
		delete(ss.holders, txn)
	} else {
		h.shared--
		if h.shared <= 0 {
			delete(ss.holders, txn)
		}
	}
	if in := m.info[txn]; in != nil {
		delete(in.held, shard)
	}
	m.pumpLocked(shard)
}

// ReleaseAll releases every lock currently held by txn and pumps all affected
// shard queues. It is the rollback entry point used after a deadlock
// preemption or any failed transaction attempt.
func (m *Manager) ReleaseAll(txn TxnID) {
	m.mu.Lock()
	defer m.mu.Unlock()

	in := m.info[txn]
	shards := make([]ShardID, 0)
	if in != nil {
		for shard := range in.held {
			shards = append(shards, shard)
		}
	}
	// Defensive: also scan shards in case bookkeeping drifted.
	for shard, ss := range m.shards {
		if _, ok := ss.holders[txn]; ok {
			already := false
			for _, s := range shards {
				if s == shard {
					already = true
					break
				}
			}
			if !already {
				shards = append(shards, shard)
			}
		}
	}

	for _, shard := range shards {
		ss := m.shards[shard]
		if ss != nil {
			delete(ss.holders, txn)
		}
		if in != nil {
			delete(in.held, shard)
		}
		m.pumpLocked(shard)
	}
}

// Unregister drops transaction bookkeeping after the transaction has released
// all locks and has no outstanding wait. It keeps long-running managers from
// accumulating per-transaction metadata.
func (m *Manager) Unregister(txn TxnID) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if w := m.waiting[txn]; w != nil {
		return
	}
	delete(m.info, txn)
}

// Abort cancels an outstanding wait of txn with ErrAborted. It does not release
// held locks; call ReleaseAll afterwards. Returns true if a waiter existed.
func (m *Manager) Abort(txn TxnID) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	w := m.waiting[txn]
	if w == nil {
		return false
	}
	m.removeQueueLocked(w)
	delete(m.waiting, txn)
	m.completeLocked(w, ErrAborted)
	m.stats.AbortedWaits++
	m.pumpLocked(w.shard)
	return true
}

// Stats returns a copy of the counters.
func (m *Manager) Stats() Stats {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.stats
}

// DeadlockEvents returns a copy of the retained preemption events, oldest
// first.
func (m *Manager) DeadlockEvents() []DeadlockEvent {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make([]DeadlockEvent, len(m.events))
	copy(out, m.events)
	for i := range out {
		out[i].Cycle = append([]TxnID(nil), m.events[i].Cycle...)
	}
	return out
}

// WaitForGraph returns the current WFG as txn -> blocked-on txns. Useful for
// diagnostics and tests.
func (m *Manager) WaitForGraph() map[TxnID][]TxnID {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make(map[TxnID][]TxnID, len(m.waiting))
	for txn, w := range m.waiting {
		out[txn] = m.waitTargetsLocked(w)
	}
	return out
}

// HeldLocks returns the shards currently held (in any mode) by each txn.
func (m *Manager) HeldLocks() map[TxnID][]ShardID {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make(map[TxnID][]ShardID, len(m.info))
	for txn, in := range m.info {
		shards := make([]ShardID, 0, len(in.held))
		for shard := range in.held {
			shards = append(shards, shard)
		}
		sort.Slice(shards, func(i, j int) bool { return shards[i] < shards[j] })
		out[txn] = shards
	}
	return out
}

func (m *Manager) acquire(ctx context.Context, txn TxnID, shard ShardID, want Mode) error {
	if ctx == nil {
		ctx = context.Background()
	}
	if err := ctx.Err(); err != nil {
		return err
	}

	m.mu.Lock()
	m.infoLocked(txn)
	ss := m.shardLocked(shard)

	// Fast path: no queued waiter ahead and the request is compatible now.
	if len(ss.queue) == 0 && m.canGrantLocked(txn, shard, want) {
		m.grantHoldLocked(txn, shard, want)
		m.mu.Unlock()
		return nil
	}

	m.nextWait++
	w := &waiter{
		txn:   txn,
		shard: shard,
		mode:  want,
		seq:   m.nextWait,
		done:  make(chan error, 1),
	}
	ss.queue = append(ss.queue, w)
	m.waiting[txn] = w
	m.stats.WaitRegistrations++

	// Registering a wait can close a cycle. Detect and preempt immediately,
	// while still holding the manager lock so the graph cannot change between
	// detection and victim removal.
	m.detectAndBreakCyclesLocked()
	m.mu.Unlock()

	return m.waitFor(ctx, w)
}

func (m *Manager) waitFor(ctx context.Context, w *waiter) error {
	select {
	case err := <-w.done:
		return err
	case <-ctx.Done():
		m.mu.Lock()
		defer m.mu.Unlock()
		if w.resolved {
			return w.err
		}
		m.removeQueueLocked(w)
		if cur := m.waiting[w.txn]; cur == w {
			delete(m.waiting, w.txn)
		}
		m.stats.CanceledWaits++
		m.completeLocked(w, ctx.Err())
		m.pumpLocked(w.shard)
		return ctx.Err()
	}
}

// detectAndBreakCyclesLocked builds the WFG from all outstanding waiters and
// repeatedly finds a cycle and preempts one victim until the graph is
// acyclic. Peeling every cycle present at one registration prevents leaving a
// second cycle whose members are all already parked (no further registration
// would trigger detection). Must be called with m.mu held.
func (m *Manager) detectAndBreakCyclesLocked() {
	for {
		cycle := m.findCycleLocked()
		if cycle == nil {
			return
		}
		m.stats.CyclesDetected++

		cycleTxns := make([]TxnID, len(cycle))
		for i, node := range cycle {
			cycleTxns[i] = TxnID(node)
		}
		victim := m.selectVictimLocked(cycleTxns)
		if !m.preemptVictimLocked(victim, cycleTxns) {
			// The selected cycle node has no waiter (unreachable for a valid
			// cycle); stop rather than spin.
			return
		}
	}
}

// findCycleLocked builds the current WFG (holder conflicts plus FIFO head-of-
// line queue dependencies) and returns one cycle. Must be called with m.mu.
func (m *Manager) findCycleLocked() []wfg.ID {
	graph := wfg.New()
	for txn, w := range m.waiting {
		for _, target := range m.waitTargetsLocked(w) {
			graph.AddEdge(wfg.ID(txn), wfg.ID(target))
		}
	}
	return graph.Cycle()
}

// preemptVictimLocked removes the victim's outstanding waiter, completes it
// with ErrDeadlock, records the event/stats and pumps the affected queue. It
// reports whether a waiter was preempted. Must be called with m.mu held.
func (m *Manager) preemptVictimLocked(victim TxnID, cycleTxns []TxnID) bool {
	event := DeadlockEvent{
		At:     time.Now(),
		Cycle:  append([]TxnID(nil), cycleTxns...),
		Victim: victim,
		Policy: m.policy,
	}
	if m.eventsMax > 0 {
		m.events = append(m.events, event)
		if len(m.events) > m.eventsMax {
			m.events = m.events[len(m.events)-m.eventsMax:]
		}
	}

	w := m.waiting[victim]
	if w == nil {
		return false
	}
	m.removeQueueLocked(w)
	delete(m.waiting, victim)
	m.completeLocked(w, &DeadlockError{Cycle: append([]TxnID(nil), cycleTxns...), Victim: victim})
	m.stats.VictimsPreempted++

	// Removing the victim's queue entry may let the next queued request become
	// grantable; held locks are released later by the victim's rollback.
	m.pumpLocked(w.shard)
	return true
}

// waitTargetsLocked returns every transaction that w is currently waiting on:
// the conflicting lock holders plus the FIFO queue head when w is queued
// behind it. The queue-head edge is essential: strict FIFO head-of-line
// blocking can stall a request compatible with current holders (for example a
// shared request behind an exclusive waiter), and that dependency is invisible
// in holder state alone. Must be called with m.mu held.
func (m *Manager) waitTargetsLocked(w *waiter) []TxnID {
	targets := m.blockedOnLocked(w)
	if ss := m.shards[w.shard]; ss != nil && len(ss.queue) > 0 && ss.queue[0] != w {
		if head := ss.queue[0]; head.txn != w.txn {
			targets = append(targets, head.txn)
		}
	}
	if len(targets) > 1 {
		sort.Slice(targets, func(i, j int) bool { return targets[i] < targets[j] })
		dedup := targets[:0]
		for _, target := range targets {
			if len(dedup) == 0 || dedup[len(dedup)-1] != target {
				dedup = append(dedup, target)
			}
		}
		targets = dedup
	}
	return targets
}

func (m *Manager) selectVictimLocked(cycle []TxnID) TxnID {
	switch m.policy {
	case VictimYoungest:
		victim := cycle[0]
		for _, txn := range cycle[1:] {
			if m.infoLocked(txn).born > m.infoLocked(victim).born {
				victim = txn
			}
		}
		return victim
	case VictimOldest:
		victim := cycle[0]
		for _, txn := range cycle[1:] {
			if m.infoLocked(txn).born < m.infoLocked(victim).born {
				victim = txn
			}
		}
		return victim
	case VictimRandom:
		return cycle[m.rng.Intn(len(cycle))]
	case VictimLeastWork:
		fallthrough
	default:
		victim := cycle[0]
		for _, txn := range cycle[1:] {
			candidate := m.infoLocked(txn)
			current := m.infoLocked(victim)
			if len(candidate.held) < len(current.held) ||
				(len(candidate.held) == len(current.held) && candidate.born > current.born) {
				victim = txn
			}
		}
		return victim
	}
}

// blockedOnLocked returns the current lock holders that conflict with w.
// Must be called with m.mu held.
func (m *Manager) blockedOnLocked(w *waiter) []TxnID {
	ss := m.shards[w.shard]
	if ss == nil {
		return nil
	}
	var blocked []TxnID
	for other, h := range ss.holders {
		if other == w.txn {
			// The transaction's own shared hold is the lock being upgraded.
			continue
		}
		if w.mode == Shared && !h.exclusive {
			// Shared requests only conflict with exclusive holders.
			continue
		}
		blocked = append(blocked, other)
	}
	sort.Slice(blocked, func(i, j int) bool { return blocked[i] < blocked[j] })
	return blocked
}

// canGrantLocked reports whether want can be granted to txn immediately given
// current holders. Must be called with m.mu held.
func (m *Manager) canGrantLocked(txn TxnID, shard ShardID, want Mode) bool {
	ss := m.shards[shard]
	h := ss.holders[txn]

	if want == Shared {
		if h != nil {
			if h.exclusive || h.shared > 0 {
				return true
			}
		}
		for other, oh := range ss.holders {
			if other == txn {
				continue
			}
			if oh.exclusive {
				return false
			}
		}
		return true
	}

	// Exclusive request.
	if h != nil && h.exclusive {
		return true
	}
	if h != nil && h.shared > 0 {
		// In-place upgrade: only the transaction's own shared hold exists.
		for other := range ss.holders {
			if other != txn {
				return false
			}
		}
		return true
	}
	return len(ss.holders) == 0
}

// grantHoldLocked updates holder state for a granted request. Must be called
// with m.mu held.
func (m *Manager) grantHoldLocked(txn TxnID, shard ShardID, want Mode) {
	ss := m.shardLocked(shard)
	in := m.infoLocked(txn)
	h := ss.holders[txn]

	if want == Shared {
		if h == nil {
			h = &hold{}
			ss.holders[txn] = h
		}
		if !h.exclusive {
			h.shared++
			m.stats.SharedAcquisitions++
		}
	} else {
		if h == nil {
			h = &hold{}
			ss.holders[txn] = h
		}
		switch {
		case h.exclusive:
			// Idempotent exclusive re-acquisition.
		case h.shared > 0:
			h.exclusive = true
			h.shared = 0
			m.stats.Upgrades++
			m.stats.ExclusiveAcquisitions++
		default:
			h.exclusive = true
			m.stats.ExclusiveAcquisitions++
		}
	}
	in.held[shard] = struct{}{}
}

// pumpLocked grants as many queued waiters as possible from the queue head.
// The queue is FIFO and head-of-line blocking is intentional: it keeps grant
// order fair and makes the WFG edge set exactly describe who blocks whom.
// Must be called with m.mu held.
func (m *Manager) pumpLocked(shard ShardID) {
	ss := m.shards[shard]
	if ss == nil {
		return
	}
	for len(ss.queue) > 0 {
		w := ss.queue[0]
		if !m.canGrantLocked(w.txn, shard, w.mode) {
			break
		}
		ss.queue = ss.queue[1:]
		m.grantHoldLocked(w.txn, shard, w.mode)
		delete(m.waiting, w.txn)
		m.completeLocked(w, nil)
	}
}

func (m *Manager) removeQueueLocked(w *waiter) {
	ss := m.shards[w.shard]
	if ss == nil {
		return
	}
	for i, q := range ss.queue {
		if q == w {
			ss.queue = append(ss.queue[:i], ss.queue[i+1:]...)
			return
		}
	}
}

func (m *Manager) completeLocked(w *waiter, err error) {
	if w.resolved {
		return
	}
	w.resolved = true
	w.err = err
	w.done <- err
}

func (m *Manager) shardLocked(shard ShardID) *shardState {
	ss := m.shards[shard]
	if ss == nil {
		ss = &shardState{holders: make(map[TxnID]*hold)}
		m.shards[shard] = ss
	}
	return ss
}

func (m *Manager) infoLocked(txn TxnID) *txnInfo {
	in := m.info[txn]
	if in == nil {
		m.nextTxn++
		in = &txnInfo{id: txn, born: m.nextTxn, held: make(map[ShardID]struct{})}
		m.info[txn] = in
	}
	return in
}
