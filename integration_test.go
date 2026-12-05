package eventfabric_test

import (
	"context"
	"errors"
	"fmt"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-6f7d8df0a7/outbox"
	"prescreen.local/ps-6f7d8df0a7/projector"
)

type integrationProjection struct {
	mu     sync.Mutex
	refs   []projector.Ref
	counts map[projector.Ref]int
}

func (p *integrationProjection) Handle(_ context.Context, event projector.Event) error {
	p.mu.Lock()
	defer p.mu.Unlock()
	ref := event.Ref()
	p.refs = append(p.refs, ref)
	if p.counts == nil {
		p.counts = make(map[projector.Ref]int)
	}
	p.counts[ref]++
	return nil
}

func (p *integrationProjection) snapshot() []projector.Ref {
	p.mu.Lock()
	defer p.mu.Unlock()
	return append([]projector.Ref(nil), p.refs...)
}

type outboxProjectorAdapter struct {
	engine *projector.Projector
}

func (a *outboxProjectorAdapter) Publish(ctx context.Context, record *outbox.Record) error {
	event := projector.Event{
		ID:       record.ID,
		StreamID: record.AggregateID,
		Seq:      uint64(record.Seq),
		Type:     record.Type,
		Payload:  record.Payload,
		Clock:    projector.VectorClock{record.AggregateID: uint64(record.Seq)},
	}
	if err := a.engine.Ingest(ctx, event); err != nil {
		if errors.Is(err, projector.ErrDuplicate) {
			return nil
		}
		return err
	}
	return nil
}

func TestOutboxRelayToCausalProjectorEndToEnd(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	store := outbox.NewMemoryStore()
	const aggregateCount = 4
	const sequenceCount = 4
	events := make([]outbox.Event, 0, aggregateCount*sequenceCount)
	for aggregate := 0; aggregate < aggregateCount; aggregate++ {
		aggregateID := fmt.Sprintf("stream-%d", aggregate)
		for seq := int64(1); seq <= sequenceCount; seq++ {
			events = append(events, outbox.Event{
				ID:          fmt.Sprintf("outbox-%d-%d", aggregate, seq),
				AggregateID: aggregateID,
				Seq:         seq,
				Type:        "domain-event",
				Payload:     []byte(fmt.Sprintf("%d-%d", aggregate, seq)),
			})
		}
	}
	if err := store.Append(ctx, events...); err != nil {
		t.Fatalf("Append outbox events: %v", err)
	}

	projection := &integrationProjection{}
	engine := projector.New(projector.Config{BufferCapacity: 64}, projection.Handle)
	relay, err := outbox.NewRelay(store, &outboxProjectorAdapter{engine: engine}, outbox.Config{
		Owner:              "end-to-end-relay",
		LeaseTTL:           time.Second,
		PollInterval:       2 * time.Millisecond,
		ClaimLimit:         16,
		MaxAttempts:        3,
		LeaseRenewInterval: -1,
	})
	if err != nil {
		t.Fatalf("NewRelay: %v", err)
	}

	runDone := make(chan struct{})
	go func() {
		defer close(runDone)
		_ = relay.Run(ctx)
	}()

	deadline := time.Now().Add(10 * time.Second)
	for time.Now().Before(deadline) {
		stats, err := store.Stats(ctx)
		if err == nil && stats.Published == int64(aggregateCount*sequenceCount) {
			break
		}
		time.Sleep(2 * time.Millisecond)
	}

	cancel()
	<-runDone

	refs := projection.snapshot()
	if len(refs) != aggregateCount*sequenceCount {
		t.Fatalf("projected refs = %d, want %d", len(refs), aggregateCount*sequenceCount)
	}
	lastSequence := make(map[string]uint64)
	for _, ref := range refs {
		if ref.Seq != lastSequence[ref.StreamID]+1 {
			t.Fatalf("stream %s callback order violation at seq %d after %d; refs=%v", ref.StreamID, ref.Seq, lastSequence[ref.StreamID], refs)
		}
		lastSequence[ref.StreamID] = ref.Seq
	}
	if engine.AppliedCount() != uint64(aggregateCount*sequenceCount) {
		t.Fatalf("projector applied count = %d", engine.AppliedCount())
	}
}
