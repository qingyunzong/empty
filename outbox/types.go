package outbox

import (
	"context"
	"errors"
	"fmt"
	"time"
)

// Status is the durable state of an outbox record.
type Status string

const (
	StatusPending    Status = "PENDING"
	StatusClaimed    Status = "CLAIMED"
	StatusPublished  Status = "PUBLISHED"
	StatusDeadLetter Status = "DEAD_LETTER"
)

var (
	ErrInvalidArgument   = errors.New("outbox: invalid argument")
	ErrNotFound          = errors.New("outbox: record not found")
	ErrDuplicate         = errors.New("outbox: duplicate event")
	ErrConflict          = errors.New("outbox: optimistic version conflict")
	ErrLeaseLost         = fmt.Errorf("%w: lease expired or superseded", ErrConflict)
	ErrInvalidTransition = errors.New("outbox: invalid state transition")
)

// Event is the business event appended to the transactional outbox.
type Event struct {
	ID          string
	AggregateID string
	Seq         int64
	Type        string
	Payload     []byte
	Headers     map[string]string

	// MaxAttempts overrides Relay.Config.MaxAttempts for this event.
	// Zero means the relay configuration is used.
	MaxAttempts int
	CreatedAt   time.Time
}

// Clone returns a deep copy so callers and the store do not share maps/slices.
func (e Event) Clone() Event {
	clone := e
	if e.Payload != nil {
		clone.Payload = append([]byte(nil), e.Payload...)
	}
	if e.Headers != nil {
		clone.Headers = make(map[string]string, len(e.Headers))
		for key, value := range e.Headers {
			clone.Headers[key] = value
		}
	}
	return clone
}

// Record is the persisted outbox event plus relay state.
type Record struct {
	Event

	Status         Status
	Revision       int64
	Attempts       int
	LeaseOwner     string
	LeaseToken     string
	LeaseExpiresAt time.Time
	NextRetryAt    time.Time
	ClaimedAt      time.Time
	UpdatedAt      time.Time
	LastError      string
	PublishedAt    *time.Time
	DeadAt         *time.Time
}

// Clone returns a deep copy of the record.
func (r *Record) Clone() *Record {
	if r == nil {
		return nil
	}
	clone := *r
	clone.Event = r.Event.Clone()
	if r.PublishedAt != nil {
		publishedAt := *r.PublishedAt
		clone.PublishedAt = &publishedAt
	}
	if r.DeadAt != nil {
		deadAt := *r.DeadAt
		clone.DeadAt = &deadAt
	}
	return &clone
}

// SequenceKey identifies the strict ordering coordinate inside an aggregate.
func (r *Record) SequenceKey() string {
	return SequenceKey(r.AggregateID, r.Seq)
}

// SequenceKey builds the aggregate/sequence coordinate.
func SequenceKey(aggregateID string, seq int64) string {
	return aggregateID + ":" + fmt.Sprintf("%d", seq)
}

// Publisher delivers one claimed record to the downstream broker or bus.
type Publisher interface {
	Publish(context.Context, *Record) error
}

// PublisherFunc adapts a function to a Publisher.
type PublisherFunc func(context.Context, *Record) error

// Publish implements Publisher.
func (f PublisherFunc) Publish(ctx context.Context, record *Record) error {
	return f(ctx, record)
}

// ClaimRequest describes one atomic lease claim batch.
type ClaimRequest struct {
	Owner      string
	LeaseToken string
	Now        time.Time
	LeaseTTL   time.Duration
	Limit      int
}

// Failure describes a failed delivery attempt and its retry decision.
type Failure struct {
	Cause       error
	At          time.Time
	NextRetryAt time.Time
	MaxAttempts int
}

// Stats is a point-in-time outbox count.
type Stats struct {
	Total      int64
	Pending    int64
	Claimed    int64
	Published  int64
	DeadLetter int64
}

// Store is the persistence boundary for the relay. A production embedding can
// implement it over the same transactional database as the business write.
type Store interface {
	Append(ctx context.Context, events ...Event) error
	Get(ctx context.Context, id string) (*Record, error)
	ClaimDue(ctx context.Context, request ClaimRequest) ([]*Record, error)
	Succeed(ctx context.Context, id string, revision int64, leaseToken string, now time.Time) error
	Fail(ctx context.Context, id string, revision int64, leaseToken string, failure Failure) error
	RenewLease(ctx context.Context, id string, revision int64, leaseToken string, expiresAt time.Time) error
	RequeueDeadLetter(ctx context.Context, id string, now time.Time) error
	ListDeadLetters(ctx context.Context, limit int) ([]*Record, error)
	Stats(ctx context.Context) (Stats, error)
}
