// Package zktree implements an embeddable coordination-service kernel:
// a fixed-step bucketed session tracker, a hierarchical node tree with
// ZooKeeper-compatible node semantics, and one-time / persistent recursive
// watcher coordination.
//
// All types are safe for concurrent use. Time is represented by an explicit
// logical clock in milliseconds, which keeps bucket boundaries deterministic
// and makes the engine independent of wall-clock scheduling.
package zktree

import (
	"errors"
	"sort"
	"sync"
)

var (
	// ErrSessionExists is returned when a session id is created twice.
	ErrSessionExists = errors.New("zktree: session already exists")
	// ErrNoSession is returned when an operation references an unknown session.
	ErrNoSession = errors.New("zktree: session does not exist")
)

// sessionEntry is the per-session record kept by SessionTracker.
type sessionEntry struct {
	id       int64
	timeout  int64 // negotiated timeout in milliseconds
	deadline int64 // tick-aligned expiry bucket the session currently lives in
}

// SessionTracker maintains client sessions in fixed tickTime-aligned expiry
// buckets. Every session is stored in exactly one bucket; renewals move a
// session between two bucket sets in O(1).
type SessionTracker struct {
	mu sync.Mutex

	tickTime int64
	minTO    int64
	maxTO    int64

	sessions map[int64]*sessionEntry
	buckets  map[int64]map[int64]*sessionEntry // bucket deadline -> session id -> entry
}

// NewSessionTracker creates a tracker whose buckets are aligned to tickTime.
// Timeout negotiation clamps every client request into [minTimeout, maxTimeout].
func NewSessionTracker(tickTime, minTimeout, maxTimeout int64) (*SessionTracker, error) {
	if tickTime <= 0 {
		return nil, errors.New("zktree: tickTime must be positive")
	}
	if minTimeout < tickTime {
		return nil, errors.New("zktree: minSessionTimeout must be >= tickTime")
	}
	if maxTimeout < minTimeout {
		return nil, errors.New("zktree: maxSessionTimeout must be >= minSessionTimeout")
	}
	return &SessionTracker{
		tickTime: tickTime,
		minTO:    minTimeout,
		maxTO:    maxTimeout,
		sessions: make(map[int64]*sessionEntry),
		buckets:  make(map[int64]map[int64]*sessionEntry),
	}, nil
}

// NegotiateTimeout clamps a client requested timeout into the configured
// [minSessionTimeout, maxSessionTimeout] range.
func (t *SessionTracker) NegotiateTimeout(requested int64) int64 {
	t.mu.Lock()
	defer t.mu.Unlock()
	switch {
	case requested < t.minTO:
		return t.minTO
	case requested > t.maxTO:
		return t.maxTO
	default:
		return requested
	}
}

// roundToBucket rounds now+timeout up to the next tickTime boundary, matching
// the classic ZooKeeper ExpiryQueue semantics: a timeout that already lands on
// a boundary is pushed one full tick into the future.
func (t *SessionTracker) roundToBucket(now, timeout int64) int64 {
	expiry := now + timeout
	return (expiry/t.tickTime + 1) * t.tickTime
}

// CreateSession registers a new session. The requested timeout is negotiated
// into the configured range and its expiry is aligned to the next bucket
// boundary. The negotiated timeout and the resulting deadline are returned.
func (t *SessionTracker) CreateSession(id, requestedTimeout, now int64) (timeout, deadline int64, err error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if _, ok := t.sessions[id]; ok {
		return 0, 0, ErrSessionExists
	}
	timeout = t.negotiateLocked(requestedTimeout)
	deadline = t.roundToBucket(now, timeout)
	entry := &sessionEntry{id: id, timeout: timeout, deadline: deadline}
	t.sessions[id] = entry
	bucket := t.buckets[deadline]
	if bucket == nil {
		bucket = make(map[int64]*sessionEntry)
		t.buckets[deadline] = bucket
	}
	bucket[id] = entry
	return timeout, deadline, nil
}

func (t *SessionTracker) negotiateLocked(requested int64) int64 {
	switch {
	case requested < t.minTO:
		return t.minTO
	case requested > t.maxTO:
		return t.maxTO
	default:
		return requested
	}
}

// TouchSession renews a session by moving it to the bucket derived from now
// and its negotiated timeout. The move is O(1): one deletion from the old
// bucket set and one insertion into the new one.
func (t *SessionTracker) TouchSession(id, now int64) (deadline int64, err error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	entry, ok := t.sessions[id]
	if !ok {
		return 0, ErrNoSession
	}
	newDeadline := t.roundToBucket(now, entry.timeout)
	if newDeadline == entry.deadline {
		return entry.deadline, nil
	}
	t.removeFromBucketLocked(entry)
	entry.deadline = newDeadline
	bucket := t.buckets[newDeadline]
	if bucket == nil {
		bucket = make(map[int64]*sessionEntry)
		t.buckets[newDeadline] = bucket
	}
	bucket[id] = entry
	return newDeadline, nil
}

// RemoveSession closes a session and detaches it from its bucket. It does not
// touch any tree state; callers drive ephemeral-node cleanup separately so
// that an explicit close and a timeout expiry share the same cleanup path.
func (t *SessionTracker) RemoveSession(id int64) error {
	t.mu.Lock()
	defer t.mu.Unlock()
	entry, ok := t.sessions[id]
	if !ok {
		return ErrNoSession
	}
	t.removeFromBucketLocked(entry)
	delete(t.sessions, id)
	return nil
}

func (t *SessionTracker) removeFromBucketLocked(entry *sessionEntry) {
	bucket := t.buckets[entry.deadline]
	if bucket == nil {
		return
	}
	delete(bucket, entry.id)
	if len(bucket) == 0 {
		delete(t.buckets, entry.deadline)
	}
}

// CheckSession reports whether a session is currently registered.
func (t *SessionTracker) CheckSession(id int64) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	_, ok := t.sessions[id]
	return ok
}

// Deadline returns the tick-aligned bucket deadline of a session.
func (t *SessionTracker) Deadline(id int64) (int64, error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	entry, ok := t.sessions[id]
	if !ok {
		return 0, ErrNoSession
	}
	return entry.deadline, nil
}

// SessionTimeout returns the negotiated timeout of a session.
func (t *SessionTracker) SessionTimeout(id int64) (int64, error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	entry, ok := t.sessions[id]
	if !ok {
		return 0, ErrNoSession
	}
	return entry.timeout, nil
}

// Reconnect re-establishes a client before its session expires: the session is
// renewed in O(1) and all ephemeral paths owned by it survive untouched.
// Callers may use the returned ephemeral paths to re-sync the client.
func (t *SessionTracker) Reconnect(id, now int64) (deadline int64, err error) {
	return t.TouchSession(id, now)
}

// SessionCount returns the number of tracked sessions.
func (t *SessionTracker) SessionCount() int {
	t.mu.Lock()
	defer t.mu.Unlock()
	return len(t.sessions)
}

// SessionIDs returns the ids of all live sessions in ascending order.
func (t *SessionTracker) SessionIDs() []int64 {
	t.mu.Lock()
	defer t.mu.Unlock()
	ids := make([]int64, 0, len(t.sessions))
	for id := range t.sessions {
		ids = append(ids, id)
	}
	sort.Slice(ids, func(i, j int) bool { return ids[i] < ids[j] })
	return ids
}

// Expire removes and returns every session whose bucket deadline is at or
// before now. Expired sessions are returned in ascending id order so that
// callers process cascading cleanup deterministically.
func (t *SessionTracker) Expire(now int64) []int64 {
	t.mu.Lock()
	defer t.mu.Unlock()

	var deadlines []int64
	for deadline := range t.buckets {
		if deadline <= now {
			deadlines = append(deadlines, deadline)
		}
	}
	if len(deadlines) == 0 {
		return nil
	}
	sort.Slice(deadlines, func(i, j int) bool { return deadlines[i] < deadlines[j] })

	var expired []int64
	for _, deadline := range deadlines {
		bucket := t.buckets[deadline]
		for id, entry := range bucket {
			delete(t.sessions, id)
			expired = append(expired, entry.id)
		}
		delete(t.buckets, deadline)
	}
	sort.Slice(expired, func(i, j int) bool { return expired[i] < expired[j] })
	return expired
}
