package outbox_test

import (
	"context"
	"errors"
	"fmt"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-6f7d8df0a7/outbox"
)

type recordingPublisher struct {
	mu           sync.Mutex
	calls        []string
	successes    []string
	counts       map[string]int
	failAttempts map[string]int
	alwaysFail   map[string]bool
}

func newRecordingPublisher() *recordingPublisher {
	return &recordingPublisher{
		counts:       make(map[string]int),
		failAttempts: make(map[string]int),
		alwaysFail:   make(map[string]bool),
	}
}

func (p *recordingPublisher) Publish(_ context.Context, record *outbox.Record) error {
	key := record.SequenceKey()
	p.mu.Lock()
	p.calls = append(p.calls, key)
	p.counts[key]++
	fail := p.alwaysFail[key] || p.failAttempts[key] > int(record.Attempts)
	p.mu.Unlock()

	if fail {
		return errors.New("simulated broker failure")
	}

	p.mu.Lock()
	p.successes = append(p.successes, key)
	p.mu.Unlock()
	return nil
}

func (p *recordingPublisher) successSnapshot() []string {
	p.mu.Lock()
	defer p.mu.Unlock()
	return append([]string(nil), p.successes...)
}

func (p *recordingPublisher) callCount(key string) int {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.counts[key]
}

func (p *recordingPublisher) totalCalls() int {
	p.mu.Lock()
	defer p.mu.Unlock()
	return len(p.calls)
}

func (p *recordingPublisher) setAlwaysFail(key string, fail bool) {
	p.mu.Lock()
	defer p.mu.Unlock()
	p.alwaysFail[key] = fail
}

func waitForCondition(t *testing.T, timeout time.Duration, condition func() bool, message string) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if condition() {
			return
		}
		time.Sleep(2 * time.Millisecond)
	}
	t.Fatal(message)
}

func mustTick(t *testing.T, relay *outbox.Relay, ctx context.Context) {
	t.Helper()
	if err := relay.Tick(ctx); err != nil {
		t.Fatalf("Relay.Tick: %v", err)
	}
}

func TestLeasePreemptionOptimisticVersionAndExpiryTakeover(t *testing.T) {
	ctx := context.Background()
	store := outbox.NewMemoryStore()
	if err := store.Append(ctx, outbox.Event{
		ID:          "lease-event",
		AggregateID: "aggregate-1",
		Seq:         1,
		Type:        "domain-event",
		Payload:     []byte("payload"),
	}); err != nil {
		t.Fatalf("Append: %v", err)
	}

	base := time.Unix(1700000000, 0).UTC()
	firstClaim, err := store.ClaimDue(ctx, outbox.ClaimRequest{
		Owner:      "relay-a",
		LeaseToken: "token-a",
		Now:        base,
		LeaseTTL:   time.Second,
		Limit:      10,
	})
	if err != nil {
		t.Fatalf("first ClaimDue: %v", err)
	}
	if len(firstClaim) != 1 {
		t.Fatalf("claimed = %d records, want 1", len(firstClaim))
	}
	first := firstClaim[0]
	if first.Status != outbox.StatusClaimed || first.Revision != 2 || first.LeaseOwner != "relay-a" {
		t.Fatalf("unexpected first claim: %+v", first)
	}

	insideLease, err := store.ClaimDue(ctx, outbox.ClaimRequest{
		Owner:      "relay-b",
		LeaseToken: "token-b",
		Now:        base.Add(500 * time.Millisecond),
		LeaseTTL:   time.Second,
		Limit:      10,
	})
	if err != nil {
		t.Fatalf("inside-lease ClaimDue: %v", err)
	}
	if len(insideLease) != 0 {
		t.Fatalf("unexpired lease must not be preempted, got %d records", len(insideLease))
	}

	takeoverAt := base.Add(2 * time.Second)
	secondClaim, err := store.ClaimDue(ctx, outbox.ClaimRequest{
		Owner:      "relay-b",
		LeaseToken: "token-b",
		Now:        takeoverAt,
		LeaseTTL:   time.Second,
		Limit:      10,
	})
	if err != nil {
		t.Fatalf("takeover ClaimDue: %v", err)
	}
	if len(secondClaim) != 1 {
		t.Fatalf("takeover claimed = %d, want 1", len(secondClaim))
	}
	second := secondClaim[0]
	if second.Revision != 3 || second.LeaseOwner != "relay-b" || second.LeaseToken != "token-b" {
		t.Fatalf("unexpected takeover record: revision=%d owner=%s token=%s", second.Revision, second.LeaseOwner, second.LeaseToken)
	}

	staleComplete := store.Succeed(ctx, first.ID, first.Revision, first.LeaseToken, takeoverAt)
	if !errors.Is(staleComplete, outbox.ErrLeaseLost) || !errors.Is(staleComplete, outbox.ErrConflict) {
		t.Fatalf("stale completion error = %v, want ErrLeaseLost/ErrConflict", staleComplete)
	}

	if err := store.Succeed(ctx, second.ID, second.Revision, second.LeaseToken, takeoverAt); err != nil {
		t.Fatalf("current lease completion: %v", err)
	}
	published, err := store.Get(ctx, first.ID)
	if err != nil {
		t.Fatalf("Get after completion: %v", err)
	}
	if published.Status != outbox.StatusPublished || published.Revision != 4 {
		t.Fatalf("final record = status %s revision %d", published.Status, published.Revision)
	}
}

func TestMultipleRelayInstancesClaimWithoutDoublePublish(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	store := outbox.NewMemoryStore()
	const aggregateCount = 12
	const sequencesPerAggregate = 5
	events := make([]outbox.Event, 0, aggregateCount*sequencesPerAggregate)
	for aggregate := 0; aggregate < aggregateCount; aggregate++ {
		aggregateID := fmt.Sprintf("agg-%02d", aggregate)
		for seq := int64(1); seq <= sequencesPerAggregate; seq++ {
			events = append(events, outbox.Event{
				ID:          fmt.Sprintf("event-%02d-%d", aggregate, seq),
				AggregateID: aggregateID,
				Seq:         seq,
				Type:        "stress-event",
				Payload:     []byte("payload"),
			})
		}
	}
	if err := store.Append(ctx, events...); err != nil {
		t.Fatalf("Append: %v", err)
	}

	publisher := newRecordingPublisher()
	var waitGroup sync.WaitGroup
	for instance := 0; instance < 3; instance++ {
		relay, err := outbox.NewRelay(store, publisher, outbox.Config{
			Owner:              fmt.Sprintf("relay-instance-%d", instance),
			LeaseTTL:           2 * time.Second,
			PollInterval:       5 * time.Millisecond,
			ClaimLimit:         32,
			MaxAttempts:        3,
			Backoff:            outbox.ExponentialBackoff{Base: time.Millisecond, Factor: 2, Max: 10 * time.Millisecond},
			LeaseRenewInterval: -1,
		})
		if err != nil {
			t.Fatalf("NewRelay %d: %v", instance, err)
		}
		waitGroup.Add(1)
		go func() {
			defer waitGroup.Done()
			_ = relay.Run(ctx)
		}()
	}

	expected := aggregateCount * sequencesPerAggregate
	waitForCondition(t, 15*time.Second, func() bool {
		stats, err := store.Stats(ctx)
		return err == nil && stats.Published == int64(expected)
	}, "timed out waiting for all outbox events to publish")

	cancel()
	waitGroup.Wait()

	if total := publisher.totalCalls(); total != expected {
		t.Fatalf("publisher calls = %d, want exactly %d (double publish or missing)", total, expected)
	}
	successes := publisher.successSnapshot()
	if len(successes) != expected {
		t.Fatalf("successful deliveries = %d, want %d", len(successes), expected)
	}
	seen := make(map[string]int, expected)
	for _, key := range successes {
		seen[key]++
	}
	for key, count := range seen {
		if count != 1 {
			t.Fatalf("event %s published %d times, want exactly once", key, count)
		}
	}
	if len(seen) != expected {
		t.Fatalf("unique successful keys = %d, want %d", len(seen), expected)
	}
	stats, err := store.Stats(context.Background())
	if err != nil {
		t.Fatalf("Stats: %v", err)
	}
	if stats.Published != int64(expected) || stats.Pending != 0 || stats.Claimed != 0 || stats.DeadLetter != 0 {
		t.Fatalf("unexpected final stats: %+v", stats)
	}
}

func TestRelayStrictAggregateOrderRetryAndConfigurableBackoff(t *testing.T) {
	ctx := context.Background()
	store := outbox.NewMemoryStore()
	events := []outbox.Event{
		{ID: "A1", AggregateID: "A", Seq: 1, Type: "ordered"},
		{ID: "A2", AggregateID: "A", Seq: 2, Type: "ordered"},
		{ID: "A3", AggregateID: "A", Seq: 3, Type: "ordered"},
		{ID: "A4", AggregateID: "A", Seq: 4, Type: "ordered"},
		{ID: "B1", AggregateID: "B", Seq: 1, Type: "ordered"},
	}
	if err := store.Append(ctx, events...); err != nil {
		t.Fatalf("Append: %v", err)
	}

	publisher := newRecordingPublisher()
	publisher.failAttempts["A:2"] = 2
	baseTime := time.Unix(1700000100, 0).UTC()
	currentTime := baseTime
	relay, err := outbox.NewRelay(store, publisher, outbox.Config{
		Owner:              "order-relay",
		LeaseTTL:           time.Second,
		PollInterval:       time.Hour,
		ClaimLimit:         10,
		MaxAttempts:        3,
		Backoff:            outbox.ExponentialBackoff{Base: 10 * time.Millisecond, Factor: 2, Max: time.Second},
		LeaseRenewInterval: -1,
		Now:                func() time.Time { return currentTime },
	})
	if err != nil {
		t.Fatalf("NewRelay: %v", err)
	}

	mustTick(t, relay, ctx)
	if got := publisher.successSnapshot(); len(got) != 2 || got[0] != "A:1" || got[1] != "B:1" {
		t.Fatalf("first pass successes = %v, want [A:1 B:1]", got)
	}

	mustTick(t, relay, ctx)
	retryRecord, err := store.Get(ctx, "A2")
	if err != nil {
		t.Fatalf("Get A2 after first failure: %v", err)
	}
	if retryRecord.Status != outbox.StatusPending || retryRecord.Attempts != 1 {
		t.Fatalf("A2 after first failure = status %s attempts %d", retryRecord.Status, retryRecord.Attempts)
	}
	if want := baseTime.Add(10 * time.Millisecond); !retryRecord.NextRetryAt.Equal(want) {
		t.Fatalf("first next retry = %s, want %s", retryRecord.NextRetryAt, want)
	}

	currentTime = baseTime.Add(9 * time.Millisecond)
	mustTick(t, relay, ctx)
	if count := publisher.callCount("A:2"); count != 1 {
		t.Fatalf("A:2 calls before backoff deadline = %d, want 1", count)
	}

	currentTime = baseTime.Add(10 * time.Millisecond)
	mustTick(t, relay, ctx)
	retryRecord, err = store.Get(ctx, "A2")
	if err != nil {
		t.Fatalf("Get A2 after second failure: %v", err)
	}
	if retryRecord.Attempts != 2 {
		t.Fatalf("A2 attempts = %d, want 2", retryRecord.Attempts)
	}
	if want := baseTime.Add(30 * time.Millisecond); !retryRecord.NextRetryAt.Equal(want) {
		t.Fatalf("second next retry = %s, want %s (exponential 20ms after t+10ms)", retryRecord.NextRetryAt, want)
	}

	currentTime = baseTime.Add(29 * time.Millisecond)
	mustTick(t, relay, ctx)
	if count := publisher.callCount("A:2"); count != 2 {
		t.Fatalf("A:2 calls before second deadline = %d, want 2", count)
	}

	currentTime = baseTime.Add(30 * time.Millisecond)
	mustTick(t, relay, ctx)
	if count := publisher.callCount("A:2"); count != 3 {
		t.Fatalf("A:2 final delivery calls = %d, want 3", count)
	}

	mustTick(t, relay, ctx)
	mustTick(t, relay, ctx)

	wantOrder := []string{"A:1", "B:1", "A:2", "A:3", "A:4"}
	if got := publisher.successSnapshot(); !equalStrings(got, wantOrder) {
		t.Fatalf("successful publication order = %v, want %v", got, wantOrder)
	}
	finalA2, err := store.Get(ctx, "A2")
	if err != nil {
		t.Fatalf("Get final A2: %v", err)
	}
	if finalA2.Status != outbox.StatusPublished || finalA2.Attempts != 2 {
		t.Fatalf("final A2 = status %s attempts %d", finalA2.Status, finalA2.Attempts)
	}
	stats, err := store.Stats(ctx)
	if err != nil {
		t.Fatalf("Stats: %v", err)
	}
	if stats.Published != 5 {
		t.Fatalf("published stats = %d, want 5", stats.Published)
	}
}

func TestDeadLetterRoutesPoisonEventAndDoesNotBlockOtherAggregates(t *testing.T) {
	ctx := context.Background()
	store := outbox.NewMemoryStore()
	events := []outbox.Event{
		{ID: "bad1", AggregateID: "bad", Seq: 1, Type: "poison", MaxAttempts: 2},
		{ID: "bad2", AggregateID: "bad", Seq: 2, Type: "next-in-bad-aggregate"},
		{ID: "good1", AggregateID: "good", Seq: 1, Type: "healthy"},
		{ID: "good2", AggregateID: "good", Seq: 2, Type: "healthy"},
	}
	if err := store.Append(ctx, events...); err != nil {
		t.Fatalf("Append: %v", err)
	}

	publisher := newRecordingPublisher()
	publisher.alwaysFail["bad:1"] = true
	baseTime := time.Unix(1700000200, 0).UTC()
	currentTime := baseTime
	relay, err := outbox.NewRelay(store, publisher, outbox.Config{
		Owner:              "dlq-relay",
		LeaseTTL:           time.Second,
		PollInterval:       time.Hour,
		ClaimLimit:         10,
		MaxAttempts:        5,
		Backoff:            outbox.ExponentialBackoff{Base: time.Millisecond, Factor: 2, Max: 10 * time.Millisecond},
		LeaseRenewInterval: -1,
		Now:                func() time.Time { return currentTime },
	})
	if err != nil {
		t.Fatalf("NewRelay: %v", err)
	}

	mustTick(t, relay, ctx)
	currentTime = baseTime.Add(2 * time.Millisecond)
	mustTick(t, relay, ctx)
	mustTick(t, relay, ctx)

	bad1, err := store.Get(ctx, "bad1")
	if err != nil {
		t.Fatalf("Get bad1: %v", err)
	}
	if bad1.Status != outbox.StatusDeadLetter || bad1.Attempts != 2 || bad1.DeadAt == nil {
		t.Fatalf("bad1 = status %s attempts %d deadAt=%v", bad1.Status, bad1.Attempts, bad1.DeadAt)
	}
	bad2, err := store.Get(ctx, "bad2")
	if err != nil {
		t.Fatalf("Get bad2: %v", err)
	}
	if bad2.Status != outbox.StatusPending {
		t.Fatalf("DLQ head should preserve same-aggregate order; bad2 status=%s", bad2.Status)
	}
	good1, err := store.Get(ctx, "good1")
	if err != nil {
		t.Fatalf("Get good1: %v", err)
	}
	good2, err := store.Get(ctx, "good2")
	if err != nil {
		t.Fatalf("Get good2: %v", err)
	}
	if good1.Status != outbox.StatusPublished || good2.Status != outbox.StatusPublished {
		t.Fatalf("healthy aggregate blocked: good1=%s good2=%s", good1.Status, good2.Status)
	}
	deadLetters, err := store.ListDeadLetters(ctx, 10)
	if err != nil {
		t.Fatalf("ListDeadLetters: %v", err)
	}
	if len(deadLetters) != 1 || deadLetters[0].ID != "bad1" {
		t.Fatalf("dead letters = %+v", deadLetters)
	}
	if got := publisher.successSnapshot(); !equalStrings(got, []string{"good:1", "good:2"}) {
		t.Fatalf("successes before DLQ replay = %v, want good aggregate only", got)
	}

	publisher.setAlwaysFail("bad:1", false)
	if err := relay.ReplayDeadLetter(ctx, "bad1"); err != nil {
		t.Fatalf("ReplayDeadLetter: %v", err)
	}
	currentTime = baseTime.Add(3 * time.Millisecond)
	mustTick(t, relay, ctx)
	mustTick(t, relay, ctx)

	bad1, err = store.Get(ctx, "bad1")
	if err != nil {
		t.Fatalf("Get replayed bad1: %v", err)
	}
	bad2, err = store.Get(ctx, "bad2")
	if err != nil {
		t.Fatalf("Get bad2 after replay: %v", err)
	}
	if bad1.Status != outbox.StatusPublished || bad2.Status != outbox.StatusPublished {
		t.Fatalf("replayed aggregate statuses bad1=%s bad2=%s", bad1.Status, bad2.Status)
	}
	if got := publisher.successSnapshot(); !equalStrings(got, []string{"good:1", "good:2", "bad:1", "bad:2"}) {
		t.Fatalf("successes after DLQ replay = %v", got)
	}
}

func equalStrings(a, b []string) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
