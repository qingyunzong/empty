package projector

import (
	"context"
	"errors"
	"fmt"
	"sort"
	"sync"
	"time"
)

var (
	// ErrDuplicate indicates that (StreamID, EventSeq) was already applied or buffered.
	ErrDuplicate = errors.New("projector: duplicate event")
	// ErrBufferFull indicates that the bounded causal staging area is full.
	ErrBufferFull = errors.New("projector: causal buffer full")
	// ErrInvalidEvent indicates a missing or invalid event coordinate.
	ErrInvalidEvent = errors.New("projector: invalid event")
)

// Ref is the stable deduplication coordinate.
type Ref struct {
	StreamID string `json:"stream_id"`
	Seq      uint64 `json:"seq"`
}

// String returns the canonical coordinate string.
func (r Ref) String() string {
	return fmt.Sprintf("%s:%d", r.StreamID, r.Seq)
}

// Event is one causally timestamped projection input.
type Event struct {
	ID           string      `json:"id"`
	StreamID     string      `json:"stream_id"`
	Seq          uint64      `json:"seq"`
	Type         string      `json:"type"`
	Origin       string      `json:"origin,omitempty"`
	Clock        VectorClock `json:"clock,omitempty"`
	Dependencies []Ref       `json:"dependencies,omitempty"`
	Payload      []byte      `json:"payload,omitempty"`
	CreatedAt    time.Time   `json:"created_at,omitempty"`
}

// Ref returns the deduplication coordinate.
func (e Event) Ref() Ref {
	return Ref{StreamID: e.StreamID, Seq: e.Seq}
}

// Handler applies one ready event to a materialized view. The engine calls
// handlers sequentially in deterministic causal order.
type Handler func(context.Context, Event) error

// MissingClock describes one vector-clock coordinate that has not advanced.
type MissingClock struct {
	Key      string `json:"key"`
	Required uint64 `json:"required"`
}

// GapRequest asks an upstream source to fetch missing causal prerequisites.
type GapRequest struct {
	ID            string         `json:"id"`
	At            time.Time      `json:"at"`
	Waiting       Ref            `json:"waiting"`
	StreamID      string         `json:"stream_id"`
	Seq           uint64         `json:"seq"`
	MissingRefs   []Ref          `json:"missing_refs,omitempty"`
	MissingClocks []MissingClock `json:"missing_clocks,omitempty"`
}

// GapRequestFunc receives a gap fill request after the out-of-order window.
type GapRequestFunc func(context.Context, GapRequest) error

// Config configures a causal projector.
type Config struct {
	BufferCapacity   int
	OutOfOrderWindow time.Duration
	GapCooldown      time.Duration

	// Now is injectable for deterministic tests.
	Now func() time.Time

	// GapHandler is invoked by CheckGaps for each newly due gap request.
	GapHandler GapRequestFunc

	// CheckpointStore persists the dedup bitmap/watermark and applied clock.
	CheckpointStore CheckpointStore
}

func (c Config) withDefaults() Config {
	if c.BufferCapacity <= 0 {
		c.BufferCapacity = 1024
	}
	if c.OutOfOrderWindow <= 0 {
		c.OutOfOrderWindow = 5 * time.Second
	}
	if c.GapCooldown <= 0 {
		c.GapCooldown = c.OutOfOrderWindow
	}
	if c.Now == nil {
		c.Now = time.Now
	}
	return c
}

// DuplicateError wraps ErrDuplicate with the rejected coordinate.
type DuplicateError struct {
	Ref   Ref
	Stage string
}

// Error implements error.
func (e *DuplicateError) Error() string {
	return fmt.Sprintf("%s: %s at %s", ErrDuplicate, e.Ref, e.Stage)
}

// Unwrap exposes ErrDuplicate for errors.Is.
func (e *DuplicateError) Unwrap() error { return ErrDuplicate }

// ApplyError reports a projection callback failure. The event remains staged.
type ApplyError struct {
	Ref      Ref
	Attempts int
	Err      error
}

// Error implements error.
func (e *ApplyError) Error() string {
	return fmt.Sprintf("projector: apply %s failed after %d attempt(s): %v", e.Ref, e.Attempts, e.Err)
}

// Unwrap exposes the handler error.
func (e *ApplyError) Unwrap() error { return e.Err }

type pendingEvent struct {
	event          Event
	enqueuedAt     time.Time
	gapRequestedAt time.Time
	attempts       int
	lastError      string
}

// Projector buffers out-of-order events, enforces causal readiness, applies
// ready events in deterministic order, and checkpoints idempotency state.
type Projector struct {
	config      Config
	handler     Handler
	checkpoints CheckpointStore
	dedup       *DedupIndex
	clock       VectorClock

	mu      sync.Mutex
	pending map[Ref]*pendingEvent
}

// New creates a projector. A nil handler is valid for engine-only tests.
func New(config Config, handler Handler) *Projector {
	config = config.withDefaults()
	if handler == nil {
		handler = func(context.Context, Event) error { return nil }
	}
	return &Projector{
		config:      config,
		handler:     handler,
		checkpoints: config.CheckpointStore,
		dedup:       NewDedupIndex(),
		clock:       NewVectorClock(),
		pending:     make(map[Ref]*pendingEvent),
	}
}

// Restore loads the latest checkpoint before replaying an event log.
func (p *Projector) Restore(ctx context.Context) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	p.mu.Lock()
	defer p.mu.Unlock()

	if p.checkpoints == nil {
		return nil
	}
	checkpoint, err := p.checkpoints.Load(ctx)
	if errors.Is(err, ErrCheckpointNotFound) {
		return nil
	}
	if err != nil {
		return fmt.Errorf("restore projector checkpoint: %w", err)
	}
	p.dedup.Import(checkpoint.Streams)
	if len(checkpoint.AppliedClock) > 0 {
		p.clock = checkpoint.AppliedClock.Clone()
	} else {
		p.clock = NewVectorClock()
	}
	return nil
}

// Enqueue validates and stages an event without immediately draining. It
// rejects duplicates and a full bounded buffer.
func (p *Projector) Enqueue(event Event) error {
	if err := normalizeEvent(&event); err != nil {
		return err
	}

	p.mu.Lock()
	defer p.mu.Unlock()

	ref := event.Ref()
	if p.dedup.Has(ref) {
		return &DuplicateError{Ref: ref, Stage: "checkpoint or applied index"}
	}
	if _, exists := p.pending[ref]; exists {
		return &DuplicateError{Ref: ref, Stage: "causal buffer"}
	}
	if len(p.pending) >= p.config.BufferCapacity {
		return fmt.Errorf("%w: capacity=%d", ErrBufferFull, p.config.BufferCapacity)
	}

	p.pending[ref] = &pendingEvent{
		event:      event,
		enqueuedAt: p.config.Now(),
	}
	return nil
}

// Ingest stages an event and drains all currently ready events.
func (p *Projector) Ingest(ctx context.Context, event Event) error {
	if err := p.Enqueue(event); err != nil {
		return err
	}
	return p.Drain(ctx)
}

// Drain repeatedly selects the deterministic next ready event.
func (p *Projector) Drain(ctx context.Context) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.drainLocked(ctx)
}

// CheckGaps evaluates staged events and returns/requests missing prerequisites
// after the configured out-of-order window.
func (p *Projector) CheckGaps(ctx context.Context, at time.Time) ([]GapRequest, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if at.IsZero() {
		at = p.config.Now()
	}

	p.mu.Lock()
	requests := p.collectGapRequestsLocked(at)
	handler := p.config.GapHandler
	p.mu.Unlock()

	for _, request := range requests {
		if handler != nil {
			if err := handler(ctx, request); err != nil {
				return requests, fmt.Errorf("gap handler for %s: %w", request.Waiting, err)
			}
		}
	}
	return requests, nil
}

// PendingCount returns the number of staged events.
func (p *Projector) PendingCount() int {
	p.mu.Lock()
	defer p.mu.Unlock()
	return len(p.pending)
}

// AppliedCount returns the number of represented deduplicated sequences.
func (p *Projector) AppliedCount() uint64 {
	return p.dedup.Count()
}

// Watermark returns the contiguous watermark for one stream.
func (p *Projector) Watermark(streamID string) uint64 {
	return p.dedup.Watermark(streamID)
}

// AppliedClock returns a copy of the current applied vector clock.
func (p *Projector) AppliedClock() VectorClock {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.clock.Clone()
}

// Checkpoint returns a deep copy of the current checkpoint state.
func (p *Projector) Checkpoint() *Checkpoint {
	p.mu.Lock()
	defer p.mu.Unlock()
	return &Checkpoint{
		Version:      1,
		UpdatedAt:    p.config.Now().UTC(),
		AppliedClock: p.clock.Clone(),
		Streams:      p.dedup.Export(),
	}
}

func (p *Projector) drainLocked(ctx context.Context) error {
	for {
		if err := ctx.Err(); err != nil {
			return err
		}
		ready := p.readyEventsLocked()
		if len(ready) == 0 {
			return nil
		}
		sort.SliceStable(ready, func(i, j int) bool {
			return CompareEvents(ready[i].event, ready[j].event) < 0
		})
		if err := p.applyLocked(ctx, ready[0]); err != nil {
			return err
		}
	}
}

func (p *Projector) readyEventsLocked() []*pendingEvent {
	ready := make([]*pendingEvent, 0, len(p.pending))
	for _, item := range p.pending {
		if p.isReadyLocked(item.event) {
			ready = append(ready, item)
		}
	}
	return ready
}

func (p *Projector) isReadyLocked(event Event) bool {
	for _, dependency := range event.Dependencies {
		if !p.dedup.Has(dependency) {
			return false
		}
	}

	ownCoordinate := event.Origin
	if ownCoordinate == "" {
		ownCoordinate = event.StreamID
	}
	for key, required := range event.Clock {
		if key == ownCoordinate {
			// This event contributes its own coordinate; it must not wait for
			// its own clock value to already be in the applied frontier.
			continue
		}
		if p.clock.Get(key) < required {
			return false
		}
	}
	return true
}

func (p *Projector) applyLocked(ctx context.Context, item *pendingEvent) error {
	event := item.event
	if err := p.handler(ctx, event); err != nil {
		item.attempts++
		item.lastError = err.Error()
		return &ApplyError{Ref: event.Ref(), Attempts: item.attempts, Err: err}
	}

	p.dedup.Mark(event.Ref())
	p.clock.Merge(event.Clock)
	delete(p.pending, event.Ref())

	if p.checkpoints != nil {
		checkpoint := &Checkpoint{
			Version:      1,
			UpdatedAt:    p.config.Now().UTC(),
			AppliedClock: p.clock.Clone(),
			Streams:      p.dedup.Export(),
		}
		if err := p.checkpoints.Save(ctx, checkpoint); err != nil {
			return fmt.Errorf("save checkpoint for %s: %w", event.Ref(), err)
		}
	}
	return nil
}

func (p *Projector) collectGapRequestsLocked(at time.Time) []GapRequest {
	requests := make([]GapRequest, 0)
	for _, item := range p.pending {
		missingRefs, missingClocks := p.missingLocked(item.event)
		if len(missingRefs) == 0 && len(missingClocks) == 0 {
			continue
		}
		if at.Sub(item.enqueuedAt) < p.config.OutOfOrderWindow {
			continue
		}
		if !item.gapRequestedAt.IsZero() && at.Sub(item.gapRequestedAt) < p.config.GapCooldown {
			continue
		}

		event := item.event
		request := GapRequest{
			ID:            "gap-" + event.Ref().String(),
			At:            at,
			Waiting:       event.Ref(),
			StreamID:      event.StreamID,
			Seq:           event.Seq,
			MissingRefs:   missingRefs,
			MissingClocks: missingClocks,
		}
		item.gapRequestedAt = at
		requests = append(requests, request)
	}

	sort.Slice(requests, func(i, j int) bool {
		return requests[i].Waiting.String() < requests[j].Waiting.String()
	})
	return requests
}

func (p *Projector) missingLocked(event Event) ([]Ref, []MissingClock) {
	missingRefs := make([]Ref, 0, len(event.Dependencies))
	for _, dependency := range event.Dependencies {
		if !p.dedup.Has(dependency) {
			missingRefs = append(missingRefs, dependency)
		}
	}
	sort.Slice(missingRefs, func(i, j int) bool {
		return missingRefs[i].String() < missingRefs[j].String()
	})

	ownCoordinate := event.Origin
	if ownCoordinate == "" {
		ownCoordinate = event.StreamID
	}
	keys := make([]string, 0, len(event.Clock))
	for key := range event.Clock {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	missingClocks := make([]MissingClock, 0)
	for _, key := range keys {
		if key == ownCoordinate {
			continue
		}
		required := event.Clock[key]
		if p.clock.Get(key) < required {
			missingClocks = append(missingClocks, MissingClock{Key: key, Required: required})
		}
	}
	return missingRefs, missingClocks
}

func normalizeEvent(event *Event) error {
	if event.StreamID == "" {
		return fmt.Errorf("%w: stream id is required", ErrInvalidEvent)
	}
	if event.Seq == 0 {
		return fmt.Errorf("%w: event sequence must be positive", ErrInvalidEvent)
	}
	if event.ID == "" {
		event.ID = event.Ref().String()
	}
	if event.Origin == "" {
		event.Origin = event.StreamID
	}
	if event.Clock == nil {
		event.Clock = NewVectorClock()
	} else {
		event.Clock = event.Clock.Clone()
	}
	if event.Payload != nil {
		event.Payload = append([]byte(nil), event.Payload...)
	}
	if len(event.Dependencies) > 0 {
		event.Dependencies = append([]Ref(nil), event.Dependencies...)
	}
	if event.CreatedAt.IsZero() {
		event.CreatedAt = time.Now().UTC()
	}
	return nil
}
