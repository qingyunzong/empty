package outbox

import (
	"context"
	"crypto/rand"
	"fmt"
	"sort"
	"sync"
	"time"
)

// MemoryStore is a concurrency-safe in-memory outbox store. It is useful for
// tests, local development, and embeddings that supply their own durable Store.
type MemoryStore struct {
	mu       sync.RWMutex
	records  map[string]*Record
	seqIndex map[string]string
	order    []string
}

// NewMemoryStore creates an empty in-memory outbox store.
func NewMemoryStore() *MemoryStore {
	return &MemoryStore{
		records:  make(map[string]*Record),
		seqIndex: make(map[string]string),
	}
}

// Append adds events while enforcing aggregate/sequence uniqueness.
func (s *MemoryStore) Append(ctx context.Context, events ...Event) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	for _, event := range events {
		if event.AggregateID == "" {
			return fmt.Errorf("%w: aggregate id is required", ErrInvalidArgument)
		}
		if event.Seq <= 0 {
			return fmt.Errorf("%w: sequence must be positive for %s", ErrInvalidArgument, event.AggregateID)
		}
		sequenceKey := SequenceKey(event.AggregateID, event.Seq)
		if existingID, exists := s.seqIndex[sequenceKey]; exists {
			return fmt.Errorf("%w: %s already stored as %s", ErrDuplicate, sequenceKey, existingID)
		}
		if event.ID == "" {
			event.ID = NewLeaseToken("event")
		}
		if _, exists := s.records[event.ID]; exists {
			return fmt.Errorf("%w: event id %s", ErrDuplicate, event.ID)
		}
		if event.CreatedAt.IsZero() {
			event.CreatedAt = time.Now().UTC()
		}

		record := &Record{
			Event:     event.Clone(),
			Status:    StatusPending,
			Revision:  1,
			UpdatedAt: event.CreatedAt,
		}
		s.records[event.ID] = record
		s.seqIndex[sequenceKey] = event.ID
		s.order = append(s.order, event.ID)
	}
	return nil
}

// Get returns a deep copy of one record.
func (s *MemoryStore) Get(ctx context.Context, id string) (*Record, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	record, exists := s.records[id]
	if !exists {
		return nil, fmt.Errorf("%w: %s", ErrNotFound, id)
	}
	return record.Clone(), nil
}

// ClaimDue atomically claims one strict head per aggregate. Expired claims are
// eligible for takeover and receive a new revision and lease token.
func (s *MemoryStore) ClaimDue(ctx context.Context, request ClaimRequest) ([]*Record, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if request.Owner == "" {
		return nil, fmt.Errorf("%w: lease owner is required", ErrInvalidArgument)
	}
	if request.LeaseTTL <= 0 {
		return nil, fmt.Errorf("%w: lease ttl must be positive", ErrInvalidArgument)
	}
	if request.Now.IsZero() {
		request.Now = time.Now().UTC()
	}
	limit := request.Limit
	if limit <= 0 {
		limit = 16
	}
	token := request.LeaseToken
	if token == "" {
		token = NewLeaseToken("lease")
	}

	s.mu.Lock()
	defer s.mu.Unlock()

	eligibleByAggregate := make(map[string][]*Record)
	for _, id := range s.order {
		record := s.records[id]
		switch record.Status {
		case StatusPending:
			if record.NextRetryAt.IsZero() || !record.NextRetryAt.After(request.Now) {
				eligibleByAggregate[record.AggregateID] = append(eligibleByAggregate[record.AggregateID], record)
			}
		case StatusClaimed:
			if !record.LeaseExpiresAt.IsZero() && !record.LeaseExpiresAt.After(request.Now) {
				eligibleByAggregate[record.AggregateID] = append(eligibleByAggregate[record.AggregateID], record)
			}
		}
	}

	chosen := make([]*Record, 0, len(eligibleByAggregate))
	for aggregateID, records := range eligibleByAggregate {
		sort.Slice(records, func(i, j int) bool {
			return records[i].Seq < records[j].Seq
		})
		head := records[0]

		// Strict per-aggregate publication order. A non-published lower sequence
		// blocks the next head, including a record already routed to DLQ.
		blocked := false
		for _, candidate := range s.records {
			if candidate.AggregateID == aggregateID && candidate.Seq < head.Seq && candidate.Status != StatusPublished {
				blocked = true
				break
			}
		}
		if blocked {
			continue
		}
		chosen = append(chosen, head)
	}

	sort.Slice(chosen, func(i, j int) bool {
		if chosen[i].AggregateID != chosen[j].AggregateID {
			return chosen[i].AggregateID < chosen[j].AggregateID
		}
		return chosen[i].Seq < chosen[j].Seq
	})
	if len(chosen) > limit {
		chosen = chosen[:limit]
	}

	claimed := make([]*Record, 0, len(chosen))
	for _, record := range chosen {
		record.Status = StatusClaimed
		record.Revision++
		record.LeaseOwner = request.Owner
		record.LeaseToken = token
		record.LeaseExpiresAt = request.Now.Add(request.LeaseTTL)
		record.ClaimedAt = request.Now
		record.UpdatedAt = request.Now
		claimed = append(claimed, record.Clone())
	}
	return claimed, nil
}

// Succeed applies the PUBLISHED transition only to the current lease revision.
func (s *MemoryStore) Succeed(ctx context.Context, id string, revision int64, leaseToken string, now time.Time) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	record, exists := s.records[id]
	if !exists {
		return fmt.Errorf("%w: %s", ErrNotFound, id)
	}
	if record.Status != StatusClaimed {
		return fmt.Errorf("%w: %s is %s", ErrInvalidTransition, id, record.Status)
	}
	if record.Revision != revision || record.LeaseToken != leaseToken {
		return fmt.Errorf("%w: %s has revision=%d token=%q", ErrLeaseLost, id, record.Revision, leaseToken)
	}
	if !now.IsZero() && !record.LeaseExpiresAt.IsZero() && !now.Before(record.LeaseExpiresAt) {
		return fmt.Errorf("%w: %s lease expired at %s", ErrLeaseLost, id, record.LeaseExpiresAt)
	}
	if now.IsZero() {
		now = time.Now().UTC()
	}

	record.Status = StatusPublished
	record.Revision++
	record.LeaseOwner = ""
	record.LeaseToken = ""
	record.LeaseExpiresAt = time.Time{}
	record.NextRetryAt = time.Time{}
	record.LastError = ""
	publishedAt := now
	record.PublishedAt = &publishedAt
	record.UpdatedAt = now
	return nil
}

// Fail records a delivery failure. A future NextRetryAt returns the record to
// PENDING; a zero time or exhausted policy moves it to DEAD_LETTER.
func (s *MemoryStore) Fail(ctx context.Context, id string, revision int64, leaseToken string, failure Failure) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	record, exists := s.records[id]
	if !exists {
		return fmt.Errorf("%w: %s", ErrNotFound, id)
	}
	if record.Status != StatusClaimed {
		return fmt.Errorf("%w: %s is %s", ErrInvalidTransition, id, record.Status)
	}
	if record.Revision != revision || record.LeaseToken != leaseToken {
		return fmt.Errorf("%w: %s has revision=%d token=%q", ErrLeaseLost, id, record.Revision, leaseToken)
	}
	if !failure.At.IsZero() && !record.LeaseExpiresAt.IsZero() && !failure.At.Before(record.LeaseExpiresAt) {
		return fmt.Errorf("%w: %s lease expired at %s", ErrLeaseLost, id, record.LeaseExpiresAt)
	}

	record.Attempts++
	if failure.Cause != nil {
		record.LastError = failure.Cause.Error()
	} else {
		record.LastError = "unknown publish failure"
	}
	now := failure.At
	if now.IsZero() {
		now = time.Now().UTC()
	}
	record.UpdatedAt = now
	record.Revision++

	if failure.NextRetryAt.IsZero() {
		record.Status = StatusDeadLetter
		record.LeaseOwner = ""
		record.LeaseToken = ""
		record.LeaseExpiresAt = time.Time{}
		record.NextRetryAt = time.Time{}
		deadAt := now
		record.DeadAt = &deadAt
		return nil
	}

	record.Status = StatusPending
	record.LeaseOwner = ""
	record.LeaseToken = ""
	record.LeaseExpiresAt = time.Time{}
	record.NextRetryAt = failure.NextRetryAt
	return nil
}

// RenewLease extends the current lease without changing its optimistic revision.
func (s *MemoryStore) RenewLease(ctx context.Context, id string, revision int64, leaseToken string, expiresAt time.Time) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if expiresAt.IsZero() {
		return fmt.Errorf("%w: expiresAt is required", ErrInvalidArgument)
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	record, exists := s.records[id]
	if !exists {
		return fmt.Errorf("%w: %s", ErrNotFound, id)
	}
	if record.Status != StatusClaimed || record.Revision != revision || record.LeaseToken != leaseToken {
		return fmt.Errorf("%w: %s", ErrLeaseLost, id)
	}
	record.LeaseExpiresAt = expiresAt
	record.UpdatedAt = time.Now().UTC()
	return nil
}

// RequeueDeadLetter moves a manually replayed DLQ record back to PENDING.
func (s *MemoryStore) RequeueDeadLetter(ctx context.Context, id string, now time.Time) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	record, exists := s.records[id]
	if !exists {
		return fmt.Errorf("%w: %s", ErrNotFound, id)
	}
	if record.Status != StatusDeadLetter {
		return fmt.Errorf("%w: %s is %s", ErrInvalidTransition, id, record.Status)
	}
	if now.IsZero() {
		now = time.Now().UTC()
	}
	record.Status = StatusPending
	record.Attempts = 0
	record.LeaseOwner = ""
	record.LeaseToken = ""
	record.LeaseExpiresAt = time.Time{}
	record.NextRetryAt = time.Time{}
	record.DeadAt = nil
	record.Revision++
	record.UpdatedAt = now
	return nil
}

// ListDeadLetters returns dead-letter records oldest first.
func (s *MemoryStore) ListDeadLetters(ctx context.Context, limit int) ([]*Record, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if limit <= 0 {
		limit = 100
	}
	s.mu.RLock()
	defer s.mu.RUnlock()

	var dead []*Record
	for _, record := range s.records {
		if record.Status == StatusDeadLetter {
			dead = append(dead, record.Clone())
		}
	}
	sort.Slice(dead, func(i, j int) bool {
		if dead[i].DeadAt == nil || dead[j].DeadAt == nil {
			return dead[i].ID < dead[j].ID
		}
		return dead[i].DeadAt.Before(*dead[j].DeadAt)
	})
	if len(dead) > limit {
		dead = dead[:limit]
	}
	return dead, nil
}

// Stats returns current state counts.
func (s *MemoryStore) Stats(ctx context.Context) (Stats, error) {
	if err := ctx.Err(); err != nil {
		return Stats{}, err
	}
	s.mu.RLock()
	defer s.mu.RUnlock()

	var stats Stats
	stats.Total = int64(len(s.records))
	for _, record := range s.records {
		switch record.Status {
		case StatusPending:
			stats.Pending++
		case StatusClaimed:
			stats.Claimed++
		case StatusPublished:
			stats.Published++
		case StatusDeadLetter:
			stats.DeadLetter++
		}
	}
	return stats, nil
}

// NewLeaseToken creates an unpredictable lease identifier.
func NewLeaseToken(prefix string) string {
	var random [12]byte
	_, _ = rand.Read(random[:])
	return fmt.Sprintf("%s-%d-%x", prefix, time.Now().UnixNano(), random[:])
}
