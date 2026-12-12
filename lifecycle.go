package taskstate

import (
	"encoding/binary"
	"errors"
	"fmt"
	"sort"
	"time"
)

// Create registers a new pending task. IDs are unique for the lifetime of the
// WAL.
func (s *Store) Create(id string, payload []byte) error {
	if id == "" {
		return fmt.Errorf("%w: empty task ID", ErrInvalid)
	}
	if len(payload) > s.opts.MaxRecordBytes-recordHeaderSize-64 {
		return ErrRecordTooLarge
	}

	s.opMu.RLock()
	defer s.opMu.RUnlock()
	s.mu.Lock()
	if err := s.ensureOpenLocked(); err != nil {
		s.mu.Unlock()
		return err
	}
	if _, exists := s.tasks[id]; exists {
		s.mu.Unlock()
		return fmt.Errorf("%w: %q", ErrExists, id)
	}

	now := s.now()
	b, start, payloadStart, err := s.beginRecordLocked(recordCreate)
	if err != nil {
		s.mu.Unlock()
		return err
	}
	b.buf = appendString(b.buf, id)
	b.buf = binary.AppendVarint(b.buf, now)
	b.buf = binary.AppendVarint(b.buf, now)
	b.buf = appendBytes(b.buf, payload)
	if err := s.finishRecordLocked(b, start, payloadStart); err != nil {
		s.mu.Unlock()
		return err
	}

	tr := &taskRecord{
		id:        id,
		state:     StatePending,
		payload:   append([]byte(nil), payload...),
		createdAt: now,
		updatedAt: now,
		queued:    true,
	}
	s.tasks[id] = tr
	s.order = append(s.order, id)
	s.pending = append(s.pending, id)
	s.mu.Unlock()
	return s.waitBatch(b)
}

// Register is an alias for Create.
func (s *Store) Register(id string, payload []byte) error { return s.Create(id, payload) }

// Add is an alias for Create.
func (s *Store) Add(id string, payload []byte) error { return s.Create(id, payload) }

// Claim atomically leases one pending task. If there is no pending task, an
// expired lease is reclaimed. The returned token fences all later operations.
func (s *Store) Claim(owner string, ttl time.Duration) (Lease, error) {
	if owner == "" {
		return Lease{}, fmt.Errorf("%w: empty owner", ErrInvalid)
	}
	if ttl <= 0 {
		return Lease{}, fmt.Errorf("%w: non-positive lease duration", ErrInvalid)
	}

	s.opMu.RLock()
	defer s.opMu.RUnlock()
	s.mu.Lock()
	if err := s.ensureOpenLocked(); err != nil {
		s.mu.Unlock()
		return Lease{}, err
	}
	if s.nextToken == ^uint64(0) {
		s.mu.Unlock()
		return Lease{}, ErrSequenceOverflow
	}

	now := s.now()
	tr := s.takePendingLocked()
	fromExpired := false
	if tr == nil {
		tr = s.takeExpiredLocked(now)
		fromExpired = tr != nil
	}
	if tr == nil {
		s.mu.Unlock()
		return Lease{}, ErrNoPending
	}

	token := s.nextToken + 1
	expiresAt := leaseExpiry(now, ttl)

	b, start, payloadStart, err := s.beginRecordLocked(recordClaim)
	if err != nil {
		s.restoreClaimCandidateLocked(tr, fromExpired)
		s.mu.Unlock()
		return Lease{}, err
	}
	b.buf = appendString(b.buf, tr.id)
	b.buf = appendString(b.buf, owner)
	b.buf = binary.AppendUvarint(b.buf, token)
	b.buf = binary.AppendVarint(b.buf, expiresAt)
	b.buf = binary.AppendVarint(b.buf, now)
	if err := s.finishRecordLocked(b, start, payloadStart); err != nil {
		s.restoreClaimCandidateLocked(tr, fromExpired)
		s.mu.Unlock()
		return Lease{}, err
	}

	s.nextToken = token
	tr.state = StateLeased
	tr.owner = owner
	tr.token = token
	tr.expiresAt = expiresAt
	tr.updatedAt = now
	tr.queued = false
	s.pushLeaseLocked(tr)

	lease := Lease{
		TaskID:    tr.id,
		Owner:     owner,
		Token:     token,
		ExpiresAt: unixTime(expiresAt),
	}
	s.mu.Unlock()
	if err := s.waitBatch(b); err != nil {
		return Lease{}, err
	}
	return lease, nil
}

func (s *Store) restoreClaimCandidateLocked(tr *taskRecord, fromExpired bool) {
	if fromExpired {
		s.pushLeaseLocked(tr)
		return
	}
	s.enqueueLocked(tr)
}

// Acquire is an alias for Claim.
func (s *Store) Acquire(owner string, ttl time.Duration) (Lease, error) {
	return s.Claim(owner, ttl)
}

// ClaimN claims up to max tasks. It is not a transaction: if an error occurs,
// the already-returned leases remain valid.
func (s *Store) ClaimN(owner string, ttl time.Duration, max int) ([]Lease, error) {
	if max <= 0 {
		return nil, fmt.Errorf("%w: max must be positive", ErrInvalid)
	}
	out := make([]Lease, 0, max)
	for len(out) < max {
		l, err := s.Claim(owner, ttl)
		if errors.Is(err, ErrNoPending) {
			if len(out) == 0 {
				return nil, err
			}
			break
		}
		if err != nil {
			return out, err
		}
		out = append(out, l)
	}
	return out, nil
}

// Renew extends a live lease. The new expiry is now+ttl, never earlier than the
// current expiry.
func (s *Store) Renew(lease Lease, ttl time.Duration) (Lease, error) {
	if ttl <= 0 {
		return Lease{}, fmt.Errorf("%w: non-positive lease duration", ErrInvalid)
	}
	if lease.TaskID == "" || lease.Owner == "" || lease.Token == 0 {
		return Lease{}, fmt.Errorf("%w: incomplete lease", ErrInvalid)
	}

	s.opMu.RLock()
	defer s.opMu.RUnlock()
	s.mu.Lock()
	if err := s.ensureOpenLocked(); err != nil {
		s.mu.Unlock()
		return Lease{}, err
	}
	tr := s.tasks[lease.TaskID]
	if tr == nil {
		s.mu.Unlock()
		return Lease{}, fmt.Errorf("%w: %q", ErrNotFound, lease.TaskID)
	}
	if tr.state.Terminal() {
		s.mu.Unlock()
		return Lease{}, fmt.Errorf("%w: %q is %s", ErrTerminal, tr.id, tr.state)
	}
	if tr.state != StateLeased || tr.token != lease.Token || tr.owner != lease.Owner {
		s.mu.Unlock()
		return Lease{}, fmt.Errorf("%w: task %q", ErrLeaseLost, lease.TaskID)
	}
	now := s.now()
	if now >= tr.expiresAt {
		s.mu.Unlock()
		return Lease{}, fmt.Errorf("%w: task %q", ErrLeaseExpired, lease.TaskID)
	}

	expiresAt := leaseExpiry(now, ttl)
	if expiresAt <= tr.expiresAt {
		s.mu.Unlock()
		return Lease{
			TaskID:    tr.id,
			Owner:     tr.owner,
			Token:     tr.token,
			ExpiresAt: unixTime(tr.expiresAt),
		}, nil
	}

	b, start, payloadStart, err := s.beginRecordLocked(recordRenew)
	if err != nil {
		s.mu.Unlock()
		return Lease{}, err
	}
	b.buf = appendString(b.buf, tr.id)
	b.buf = binary.AppendUvarint(b.buf, tr.token)
	b.buf = binary.AppendVarint(b.buf, expiresAt)
	b.buf = binary.AppendVarint(b.buf, now)
	if err := s.finishRecordLocked(b, start, payloadStart); err != nil {
		s.mu.Unlock()
		return Lease{}, err
	}

	tr.expiresAt = expiresAt
	tr.updatedAt = now
	s.pushLeaseLocked(tr)
	s.maybeCompactLeaseHeapLocked()
	result := Lease{
		TaskID:    tr.id,
		Owner:     tr.owner,
		Token:     tr.token,
		ExpiresAt: unixTime(expiresAt),
	}
	s.mu.Unlock()
	if err := s.waitBatch(b); err != nil {
		return Lease{}, err
	}
	return result, nil
}

// Heartbeat is an alias for Renew.
func (s *Store) Heartbeat(lease Lease, ttl time.Duration) (Lease, error) {
	return s.Renew(lease, ttl)
}

// Extend is an alias for Renew.
func (s *Store) Extend(lease Lease, ttl time.Duration) (Lease, error) {
	return s.Renew(lease, ttl)
}

// Commit atomically records a successful terminal result. Repeating the same
// commit is idempotent and returns nil.
func (s *Store) Commit(lease Lease, result []byte) error {
	if lease.TaskID == "" || lease.Owner == "" || lease.Token == 0 {
		return fmt.Errorf("%w: incomplete lease", ErrInvalid)
	}
	if len(result) > s.opts.MaxRecordBytes-recordHeaderSize-64 {
		return ErrRecordTooLarge
	}

	s.opMu.RLock()
	defer s.opMu.RUnlock()
	s.mu.Lock()
	if err := s.ensureOpenLocked(); err != nil {
		s.mu.Unlock()
		return err
	}
	tr := s.tasks[lease.TaskID]
	if tr == nil {
		s.mu.Unlock()
		return fmt.Errorf("%w: %q", ErrNotFound, lease.TaskID)
	}
	if tr.state == StateCompleted && tr.token == lease.Token && tr.owner == lease.Owner {
		if equalBytes(tr.result, result) {
			s.mu.Unlock()
			return nil
		}
		s.mu.Unlock()
		return fmt.Errorf("%w: task %q", ErrCommitConflict, lease.TaskID)
	}
	if tr.state.Terminal() {
		s.mu.Unlock()
		return fmt.Errorf("%w: %q is %s", ErrTerminal, tr.id, tr.state)
	}
	if tr.state != StateLeased || tr.token != lease.Token || tr.owner != lease.Owner {
		s.mu.Unlock()
		return fmt.Errorf("%w: task %q", ErrLeaseLost, lease.TaskID)
	}
	now := s.now()
	if now >= tr.expiresAt {
		s.mu.Unlock()
		return fmt.Errorf("%w: task %q", ErrLeaseExpired, lease.TaskID)
	}

	b, start, payloadStart, err := s.beginRecordLocked(recordComplete)
	if err != nil {
		s.mu.Unlock()
		return err
	}
	b.buf = appendString(b.buf, tr.id)
	b.buf = binary.AppendUvarint(b.buf, tr.token)
	b.buf = appendBytes(b.buf, result)
	b.buf = binary.AppendVarint(b.buf, now)
	if err := s.finishRecordLocked(b, start, payloadStart); err != nil {
		s.mu.Unlock()
		return err
	}

	tr.state = StateCompleted
	tr.result = append([]byte(nil), result...)
	tr.expiresAt = 0
	tr.updatedAt = now
	tr.queued = false
	s.mu.Unlock()
	return s.waitBatch(b)
}

// Complete is an alias for Commit.
func (s *Store) Complete(lease Lease, result []byte) error { return s.Commit(lease, result) }

// Finish is an alias for Commit.
func (s *Store) Finish(lease Lease, result []byte) error { return s.Commit(lease, result) }

// Fail records a terminal failure. Repeating the same failure is idempotent.
func (s *Store) Fail(lease Lease, reason string) error {
	if lease.TaskID == "" || lease.Owner == "" || lease.Token == 0 {
		return fmt.Errorf("%w: incomplete lease", ErrInvalid)
	}

	s.opMu.RLock()
	defer s.opMu.RUnlock()
	s.mu.Lock()
	if err := s.ensureOpenLocked(); err != nil {
		s.mu.Unlock()
		return err
	}
	tr := s.tasks[lease.TaskID]
	if tr == nil {
		s.mu.Unlock()
		return fmt.Errorf("%w: %q", ErrNotFound, lease.TaskID)
	}
	if tr.state == StateFailed && tr.token == lease.Token && tr.owner == lease.Owner && tr.reason == reason {
		s.mu.Unlock()
		return nil
	}
	if tr.state.Terminal() {
		s.mu.Unlock()
		return fmt.Errorf("%w: %q is %s", ErrTerminal, tr.id, tr.state)
	}
	if tr.state != StateLeased || tr.token != lease.Token || tr.owner != lease.Owner {
		s.mu.Unlock()
		return fmt.Errorf("%w: task %q", ErrLeaseLost, lease.TaskID)
	}
	now := s.now()
	if now >= tr.expiresAt {
		s.mu.Unlock()
		return fmt.Errorf("%w: task %q", ErrLeaseExpired, lease.TaskID)
	}

	b, start, payloadStart, err := s.beginRecordLocked(recordFail)
	if err != nil {
		s.mu.Unlock()
		return err
	}
	b.buf = appendString(b.buf, tr.id)
	b.buf = binary.AppendUvarint(b.buf, tr.token)
	b.buf = appendString(b.buf, reason)
	b.buf = binary.AppendVarint(b.buf, now)
	if err := s.finishRecordLocked(b, start, payloadStart); err != nil {
		s.mu.Unlock()
		return err
	}

	tr.state = StateFailed
	tr.reason = reason
	tr.expiresAt = 0
	tr.updatedAt = now
	tr.queued = false
	s.mu.Unlock()
	return s.waitBatch(b)
}

// Release voluntarily gives a lease back. The task becomes pending and can be
// claimed by another executor; the old fencing token is invalid immediately.
func (s *Store) Release(lease Lease) error {
	if lease.TaskID == "" || lease.Token == 0 {
		return fmt.Errorf("%w: incomplete lease", ErrInvalid)
	}

	s.opMu.RLock()
	defer s.opMu.RUnlock()
	s.mu.Lock()
	if err := s.ensureOpenLocked(); err != nil {
		s.mu.Unlock()
		return err
	}
	tr := s.tasks[lease.TaskID]
	if tr == nil {
		s.mu.Unlock()
		return fmt.Errorf("%w: %q", ErrNotFound, lease.TaskID)
	}
	if tr.state == StatePending {
		s.mu.Unlock()
		return nil
	}
	if tr.state.Terminal() {
		s.mu.Unlock()
		return fmt.Errorf("%w: %q is %s", ErrTerminal, tr.id, tr.state)
	}
	if tr.state != StateLeased || tr.token != lease.Token || (lease.Owner != "" && tr.owner != lease.Owner) {
		s.mu.Unlock()
		return fmt.Errorf("%w: task %q", ErrLeaseLost, lease.TaskID)
	}

	now := s.now()
	b, start, payloadStart, err := s.beginRecordLocked(recordRelease)
	if err != nil {
		s.mu.Unlock()
		return err
	}
	b.buf = appendString(b.buf, tr.id)
	b.buf = binary.AppendUvarint(b.buf, tr.token)
	b.buf = binary.AppendVarint(b.buf, now)
	if err := s.finishRecordLocked(b, start, payloadStart); err != nil {
		s.mu.Unlock()
		return err
	}

	tr.state = StatePending
	tr.owner = ""
	tr.expiresAt = 0
	tr.updatedAt = now
	s.enqueueLocked(tr)
	s.mu.Unlock()
	return s.waitBatch(b)
}

// Abandon is an alias for Release.
func (s *Store) Abandon(lease Lease) error { return s.Release(lease) }

// Cancel makes a non-terminal task terminal. A leased task is fenced
// immediately.
func (s *Store) Cancel(id, reason string) error {
	if id == "" {
		return fmt.Errorf("%w: empty task ID", ErrInvalid)
	}

	s.opMu.RLock()
	defer s.opMu.RUnlock()
	s.mu.Lock()
	if err := s.ensureOpenLocked(); err != nil {
		s.mu.Unlock()
		return err
	}
	tr := s.tasks[id]
	if tr == nil {
		s.mu.Unlock()
		return fmt.Errorf("%w: %q", ErrNotFound, id)
	}
	if tr.state == StateCancelled && tr.reason == reason {
		s.mu.Unlock()
		return nil
	}
	if tr.state.Terminal() {
		s.mu.Unlock()
		return fmt.Errorf("%w: %q is %s", ErrTerminal, tr.id, tr.state)
	}

	now := s.now()
	b, start, payloadStart, err := s.beginRecordLocked(recordCancel)
	if err != nil {
		s.mu.Unlock()
		return err
	}
	b.buf = appendString(b.buf, tr.id)
	b.buf = appendString(b.buf, reason)
	b.buf = binary.AppendVarint(b.buf, now)
	if err := s.finishRecordLocked(b, start, payloadStart); err != nil {
		s.mu.Unlock()
		return err
	}

	tr.state = StateCancelled
	tr.reason = reason
	tr.owner = ""
	tr.expiresAt = 0
	tr.updatedAt = now
	tr.queued = false
	s.mu.Unlock()
	return s.waitBatch(b)
}

// Get returns a copy of a task.
func (s *Store) Get(id string) (Task, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	tr := s.tasks[id]
	if tr == nil {
		return Task{}, fmt.Errorf("%w: %q", ErrNotFound, id)
	}
	return tr.cloneTask(), nil
}

// Lookup returns a copy of a task and whether it exists.
func (s *Store) Lookup(id string) (Task, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	tr := s.tasks[id]
	if tr == nil {
		return Task{}, false
	}
	return tr.cloneTask(), true
}

// Tasks returns copies of all tasks, sorted by ID.
func (s *Store) Tasks() []Task {
	s.mu.Lock()
	out := make([]Task, 0, len(s.tasks))
	for _, tr := range s.tasks {
		out = append(out, tr.cloneTask())
	}
	s.mu.Unlock()
	sort.Slice(out, func(i, j int) bool { return out[i].ID < out[j].ID })
	return out
}

// Stats returns consistent task counters.
func (s *Store) Stats() Stats {
	s.mu.Lock()
	defer s.mu.Unlock()
	st := Stats{
		Total:       len(s.tasks),
		LastSeq:     s.seq,
		NextToken:   s.nextToken,
		WALBytes:    s.walBytes.Load(),
		SnapshotSeq: s.snapshotSeq,
	}
	for _, tr := range s.tasks {
		switch tr.state {
		case StatePending:
			st.Pending++
		case StateLeased:
			st.Leased++
		case StateCompleted:
			st.Completed++
		case StateFailed:
			st.Failed++
		case StateCancelled:
			st.Cancelled++
		}
	}
	return st
}
