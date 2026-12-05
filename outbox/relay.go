package outbox

import (
	"context"
	"errors"
	"fmt"
	"os"
	"time"
)

// Config configures a Relay instance. Multiple Relay instances may share one
// Store and run on different processes or replicas.
type Config struct {
	Owner string

	LeaseTTL           time.Duration
	PollInterval       time.Duration
	ClaimLimit         int
	MaxAttempts        int
	Backoff            BackoffPolicy
	LeaseRenewInterval time.Duration

	// Now is injectable for deterministic tests.
	Now func() time.Time
}

func (c Config) normalized() Config {
	if c.Owner == "" {
		host, err := os.Hostname()
		if err != nil || host == "" {
			host = "relay"
		}
		c.Owner = fmt.Sprintf("%s-%d", host, os.Getpid())
	}
	if c.LeaseTTL <= 0 {
		c.LeaseTTL = 10 * time.Second
	}
	if c.PollInterval <= 0 {
		c.PollInterval = 100 * time.Millisecond
	}
	if c.ClaimLimit <= 0 {
		c.ClaimLimit = 16
	}
	if c.MaxAttempts <= 0 {
		c.MaxAttempts = 5
	}
	if c.Backoff == nil {
		c.Backoff = ExponentialBackoff{Base: 200 * time.Millisecond, Factor: 2, Max: 30 * time.Second}
	}
	if c.Now == nil {
		c.Now = time.Now
	}
	if c.LeaseRenewInterval == 0 {
		c.LeaseRenewInterval = c.LeaseTTL / 3
	}
	if c.LeaseRenewInterval < 0 {
		c.LeaseRenewInterval = 0
	}
	return c
}

// Relay pulls due outbox records, enforces per-aggregate ordering, and drives
// the PENDING -> CLAIMED -> PUBLISHED/DEAD_LETTER state machine.
type Relay struct {
	store     Store
	publisher Publisher
	config    Config
}

// NewRelay creates a relay. Store and publisher are required.
func NewRelay(store Store, publisher Publisher, config Config) (*Relay, error) {
	if store == nil {
		return nil, fmt.Errorf("%w: store is required", ErrInvalidArgument)
	}
	if publisher == nil {
		return nil, fmt.Errorf("%w: publisher is required", ErrInvalidArgument)
	}
	return &Relay{store: store, publisher: publisher, config: config.normalized()}, nil
}

// Run polls until ctx is canceled. A terminal store error is returned to the
// caller so the process supervisor can restart the instance.
func (r *Relay) Run(ctx context.Context) error {
	ticker := time.NewTicker(r.config.PollInterval)
	defer ticker.Stop()

	for {
		if err := r.Tick(ctx); err != nil && !errors.Is(err, context.Canceled) {
			return err
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-ticker.C:
		}
	}
}

// Tick performs one claim/publish pass. It is safe to call directly in tests
// and embedded schedulers.
func (r *Relay) Tick(ctx context.Context) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	now := r.config.Now()
	request := ClaimRequest{
		Owner:      r.config.Owner,
		LeaseToken: NewLeaseToken("lease"),
		Now:        now,
		LeaseTTL:   r.config.LeaseTTL,
		Limit:      r.config.ClaimLimit,
	}
	claimed, err := r.store.ClaimDue(ctx, request)
	if err != nil {
		return fmt.Errorf("outbox claim: %w", err)
	}

	var processingErrors []error
	for _, record := range claimed {
		if err := ctx.Err(); err != nil {
			return err
		}
		if err := r.process(ctx, record); err != nil {
			processingErrors = append(processingErrors, err)
		}
	}
	return errors.Join(processingErrors...)
}

// ReplayDeadLetter returns a DLQ record to PENDING for operator-controlled
// replay.
func (r *Relay) ReplayDeadLetter(ctx context.Context, id string) error {
	return r.store.RequeueDeadLetter(ctx, id, r.config.Now())
}

func (r *Relay) process(ctx context.Context, record *Record) error {
	leaseContext, stopRenewal := r.startLeaseRenewal(ctx, record)
	defer stopRenewal()

	publishErr := r.publisher.Publish(leaseContext, record)
	if publishErr != nil {
		return r.recordFailure(ctx, record, publishErr)
	}

	now := r.config.Now()
	if err := r.store.Succeed(ctx, record.ID, record.Revision, record.LeaseToken, now); err != nil {
		return fmt.Errorf("publish record %s: %w", record.ID, err)
	}
	return nil
}

func (r *Relay) recordFailure(ctx context.Context, record *Record, publishErr error) error {
	if errors.Is(ctx.Err(), context.Canceled) {
		return ctx.Err()
	}

	maxAttempts := record.MaxAttempts
	if maxAttempts <= 0 {
		maxAttempts = r.config.MaxAttempts
	}
	if maxAttempts <= 0 {
		maxAttempts = 5
	}

	now := r.config.Now()
	exhausted := record.Attempts+1 >= maxAttempts
	failure := Failure{
		Cause:       publishErr,
		At:          now,
		MaxAttempts: maxAttempts,
	}
	if !exhausted {
		failure.NextRetryAt = now.Add(r.config.Backoff.Delay(record.Attempts))
	}

	if err := r.store.Fail(ctx, record.ID, record.Revision, record.LeaseToken, failure); err != nil {
		return fmt.Errorf("record failure %s: %w", record.ID, err)
	}
	return nil
}

func (r *Relay) startLeaseRenewal(parent context.Context, record *Record) (context.Context, func()) {
	leaseContext, cancel := context.WithCancel(parent)
	if r.config.LeaseRenewInterval <= 0 {
		return leaseContext, cancel
	}

	done := make(chan struct{})
	go func() {
		defer close(done)
		ticker := time.NewTicker(r.config.LeaseRenewInterval)
		defer ticker.Stop()

		for {
			select {
			case <-leaseContext.Done():
				return
			case <-ticker.C:
				expiresAt := r.config.Now().Add(r.config.LeaseTTL)
				if err := r.store.RenewLease(leaseContext, record.ID, record.Revision, record.LeaseToken, expiresAt); err != nil {
					cancel()
					return
				}
			}
		}
	}()

	stop := func() {
		cancel()
		<-done
	}
	return leaseContext, stop
}
