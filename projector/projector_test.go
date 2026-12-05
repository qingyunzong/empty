package projector_test

import (
	"context"
	"errors"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"prescreen.local/ps-6f7d8df0a7/projector"
)

type countHandler struct {
	mu     sync.Mutex
	calls  int
	refs   []projector.Ref
	ids    []string
	counts map[string]int
	view   map[string]string
}

func (h *countHandler) Handle(_ context.Context, event projector.Event) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.calls++
	h.refs = append(h.refs, event.Ref())
	h.ids = append(h.ids, event.ID)
	if h.counts == nil {
		h.counts = make(map[string]int)
	}
	h.counts[event.ID]++
	if h.view != nil {
		h.view[event.Type] = string(event.Payload)
	}
	return nil
}

func (h *countHandler) snapshot() (int, []projector.Ref, []string, map[string]int) {
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.calls, append([]projector.Ref(nil), h.refs...), append([]string(nil), h.ids...), mapsClone(h.counts)
}

func mapsClone(input map[string]int) map[string]int {
	result := make(map[string]int, len(input))
	for key, value := range input {
		result[key] = value
	}
	return result
}

func fixedClock() func() time.Time {
	now := time.Unix(1700000000, 0).UTC()
	return func() time.Time { return now }
}

func TestVectorClockRelations(t *testing.T) {
	before := projector.VectorClock{"stream-a": 1}
	after := projector.VectorClock{"stream-a": 2, "stream-b": 1}
	concurrent := projector.VectorClock{"stream-b": 1, "stream-c": 1}

	if relation := projector.CompareVectorClocks(before, after); relation != projector.ClockBefore {
		t.Fatalf("expected ClockBefore, got %v", relation)
	}
	if relation := projector.CompareVectorClocks(after, before); relation != projector.ClockAfter {
		t.Fatalf("expected ClockAfter, got %v", relation)
	}
	if relation := projector.CompareVectorClocks(before, concurrent); relation != projector.ClockConcurrent {
		t.Fatalf("expected ClockConcurrent, got %v", relation)
	}
	if relation := projector.CompareVectorClocks(before, before.Clone()); relation != projector.ClockEqual {
		t.Fatalf("expected ClockEqual, got %v", relation)
	}
}

func TestConcurrentConflictDeterministicWinner(t *testing.T) {
	ctx := context.Background()
	handler := &countHandler{view: make(map[string]string)}
	projectorEngine := projector.New(projector.Config{
		BufferCapacity: 16,
		Now:            fixedClock(),
	}, handler.Handle)

	eventA := projector.Event{
		ID:       "conflict-a",
		StreamID: "stream-a",
		Seq:      1,
		Type:     "account-conflict",
		Clock:    projector.VectorClock{"stream-a": 1},
		Payload:  []byte("value-a"),
	}
	eventB := projector.Event{
		ID:       "conflict-b",
		StreamID: "stream-b",
		Seq:      1,
		Type:     "account-conflict",
		Clock:    projector.VectorClock{"stream-b": 1},
		Payload:  []byte("value-b"),
	}

	if err := projectorEngine.Enqueue(eventA); err != nil {
		t.Fatalf("Enqueue eventA: %v", err)
	}
	if err := projectorEngine.Enqueue(eventB); err != nil {
		t.Fatalf("Enqueue eventB: %v", err)
	}
	if err := projectorEngine.Drain(ctx); err != nil {
		t.Fatalf("Drain: %v", err)
	}

	_, refs, _, _ := handler.snapshot()
	wantRefs := []projector.Ref{
		{StreamID: "stream-a", Seq: 1},
		{StreamID: "stream-b", Seq: 1},
	}
	if len(refs) != len(wantRefs) {
		t.Fatalf("applied refs = %v, want %v", refs, wantRefs)
	}
	for index := range wantRefs {
		if refs[index] != wantRefs[index] {
			t.Fatalf("application order = %v, want deterministic order %v", refs, wantRefs)
		}
	}

	handler.mu.Lock()
	viewValue := handler.view["account-conflict"]
	handler.mu.Unlock()
	if viewValue != "value-b" {
		t.Fatalf("resolved view = %q, want deterministic later coordinate value-b", viewValue)
	}

	winner := projector.DeterministicWinner(eventA, eventB)
	if winner.ID != "conflict-b" {
		t.Fatalf("DeterministicWinner = %q, want conflict-b", winner.ID)
	}

	older := projector.Event{ID: "causal-old", StreamID: "stream-a", Seq: 1, Clock: projector.VectorClock{"stream-a": 1}}
	newer := projector.Event{ID: "causal-new", StreamID: "stream-a", Seq: 2, Clock: projector.VectorClock{"stream-a": 2}}
	if winner := projector.DeterministicWinner(older, newer); winner.ID != "causal-new" {
		t.Fatalf("causal winner = %q, want causal-new", winner.ID)
	}
}

func TestCausalOutOfOrderBufferAndGapFill(t *testing.T) {
	ctx := context.Background()
	now := time.Unix(1700000100, 0).UTC()
	clock := func() time.Time { return now }

	handler := &countHandler{}
	var gapRequests []projector.GapRequest
	projectorEngine := projector.New(projector.Config{
		BufferCapacity:   8,
		OutOfOrderWindow: 50 * time.Millisecond,
		GapCooldown:      time.Second,
		Now:              clock,
		GapHandler: func(_ context.Context, request projector.GapRequest) error {
			gapRequests = append(gapRequests, request)
			return nil
		},
	}, handler.Handle)

	lateEvent := projector.Event{
		ID:       "shipment-1",
		StreamID: "shipment",
		Seq:      1,
		Type:     "shipment-marked",
		Clock:    projector.VectorClock{"order": 1, "shipment": 1},
		Dependencies: []projector.Ref{
			{StreamID: "order", Seq: 1},
		},
		Payload: []byte("shipped"),
	}
	if err := projectorEngine.Enqueue(lateEvent); err != nil {
		t.Fatalf("Enqueue late event: %v", err)
	}
	if projectorEngine.PendingCount() != 1 {
		t.Fatalf("pending = %d, want 1", projectorEngine.PendingCount())
	}
	if _, _, ids, _ := handler.snapshot(); len(ids) != 0 {
		t.Fatalf("late event must not apply before dependencies: %v", ids)
	}

	earlyRequests, err := projectorEngine.CheckGaps(ctx, now.Add(49*time.Millisecond))
	if err != nil {
		t.Fatalf("CheckGaps before window: %v", err)
	}
	if len(earlyRequests) != 0 || len(gapRequests) != 0 {
		t.Fatalf("gap requests before window = %d/%d", len(earlyRequests), len(gapRequests))
	}

	dueRequests, err := projectorEngine.CheckGaps(ctx, now.Add(50*time.Millisecond))
	if err != nil {
		t.Fatalf("CheckGaps after window: %v", err)
	}
	if len(dueRequests) != 1 {
		t.Fatalf("due gap requests = %d, want 1", len(dueRequests))
	}
	if len(dueRequests[0].MissingRefs) != 1 || dueRequests[0].MissingRefs[0] != (projector.Ref{StreamID: "order", Seq: 1}) {
		t.Fatalf("missing refs = %+v", dueRequests[0].MissingRefs)
	}
	if len(gapRequests) != 1 || gapRequests[0].Waiting != lateEvent.Ref() {
		t.Fatalf("GapHandler requests = %+v", gapRequests)
	}

	repeatedRequests, err := projectorEngine.CheckGaps(ctx, now.Add(51*time.Millisecond))
	if err != nil {
		t.Fatalf("CheckGaps cooldown: %v", err)
	}
	if len(repeatedRequests) != 0 {
		t.Fatalf("cooldown should suppress duplicate gap request, got %+v", repeatedRequests)
	}

	gapEvent := projector.Event{
		ID:       "order-1",
		StreamID: "order",
		Seq:      1,
		Type:     "order-created",
		Clock:    projector.VectorClock{"order": 1},
		Payload:  []byte("created"),
	}
	if err := projectorEngine.Ingest(ctx, gapEvent); err != nil {
		t.Fatalf("Ingest gap event: %v", err)
	}

	_, refs, _, counts := handler.snapshot()
	wantOrder := []projector.Ref{{StreamID: "order", Seq: 1}, {StreamID: "shipment", Seq: 1}}
	if len(refs) != 2 || refs[0] != wantOrder[0] || refs[1] != wantOrder[1] {
		t.Fatalf("unlock application order = %v, want %v", refs, wantOrder)
	}
	if counts["order-1"] != 1 || counts["shipment-1"] != 1 {
		t.Fatalf("counts = %v", counts)
	}
	if projectorEngine.PendingCount() != 0 {
		t.Fatalf("pending after fill = %d, want 0", projectorEngine.PendingCount())
	}
	if projectorEngine.AppliedCount() != 2 {
		t.Fatalf("applied count = %d, want 2", projectorEngine.AppliedCount())
	}
	if clock := projectorEngine.AppliedClock(); clock.Get("order") != 1 || clock.Get("shipment") != 1 {
		t.Fatalf("applied clock = %v", clock.CanonicalString())
	}
}

func TestBoundedCausalBufferRejectsOverflow(t *testing.T) {
	engine := projector.New(projector.Config{BufferCapacity: 1, OutOfOrderWindow: time.Hour}, nil)
	first := projector.Event{
		ID:           "waiting-1",
		StreamID:     "stream",
		Seq:          1,
		Clock:        projector.VectorClock{"missing-coordinate": 1},
		Dependencies: []projector.Ref{{StreamID: "missing-stream", Seq: 1}},
	}
	second := projector.Event{
		ID:           "waiting-2",
		StreamID:     "stream",
		Seq:          2,
		Clock:        projector.VectorClock{"missing-coordinate": 2},
		Dependencies: []projector.Ref{{StreamID: "missing-stream", Seq: 2}},
	}
	if err := engine.Enqueue(first); err != nil {
		t.Fatalf("Enqueue first: %v", err)
	}
	err := engine.Enqueue(second)
	if !errors.Is(err, projector.ErrBufferFull) {
		t.Fatalf("Enqueue overflow error = %v, want ErrBufferFull", err)
	}
	if engine.PendingCount() != 1 {
		t.Fatalf("pending = %d, want capacity 1", engine.PendingCount())
	}
}

func TestCompressedBitmapWatermarkDedup(t *testing.T) {
	index := projector.NewDedupIndex()
	high := projector.Ref{StreamID: "orders", Seq: 100}
	low := projector.Ref{StreamID: "orders", Seq: 1}

	if !index.Mark(high) {
		t.Fatal("Mark high sequence should succeed")
	}
	if index.Has(low) {
		t.Fatal("seq 1 should not exist before marking")
	}
	if !index.Has(high) {
		t.Fatal("high bitmap bit should be present")
	}
	if !index.Mark(low) {
		t.Fatal("Mark low sequence should succeed and advance watermark")
	}
	if index.Watermark("orders") != 1 {
		t.Fatalf("watermark = %d, want 1", index.Watermark("orders"))
	}
	if !index.Has(low) || !index.Has(high) {
		t.Fatal("watermark and sparse bitmap entries should both deduplicate")
	}
	if index.Mark(high) {
		t.Fatal("duplicate high sequence should return false")
	}

	checkpoint := index.Export()
	streamCheckpoint := checkpoint["orders"]
	if streamCheckpoint.Watermark != 1 {
		t.Fatalf("export watermark = %d, want 1", streamCheckpoint.Watermark)
	}
	if streamCheckpoint.Words[1] == 0 {
		t.Fatalf("sparse compressed bitmap word for seq 100 is missing: %+v", streamCheckpoint.Words)
	}

	restored := projector.NewDedupIndex()
	restored.Import(checkpoint)
	if !restored.Has(low) || !restored.Has(high) {
		t.Fatal("restored watermark/bitmap failed to intercept old events")
	}
	if restored.Has(projector.Ref{StreamID: "orders", Seq: 2}) {
		t.Fatal("unapplied seq 2 must not be deduplicated")
	}
}

type failingCheckpointStore struct {
	inner           *projector.FileCheckpointStore
	failAtWatermark uint64
}

func (s *failingCheckpointStore) Load(ctx context.Context) (*projector.Checkpoint, error) {
	return s.inner.Load(ctx)
}

func (s *failingCheckpointStore) Save(ctx context.Context, checkpoint *projector.Checkpoint) error {
	if stream, ok := checkpoint.Streams["a"]; ok && stream.Watermark >= s.failAtWatermark {
		return errors.New("simulated checkpoint write failure")
	}
	return s.inner.Save(ctx, checkpoint)
}

func TestProjectorRestartIdempotentReplay(t *testing.T) {
	ctx := context.Background()
	checkpointPath := filepath.Join(t.TempDir(), "projector", "checkpoint.json")
	fileStore, err := projector.NewFileCheckpointStore(checkpointPath)
	if err != nil {
		t.Fatalf("NewFileCheckpointStore: %v", err)
	}

	event1 := projector.Event{ID: "evt-1", StreamID: "a", Seq: 1, Type: "set", Clock: projector.VectorClock{"a": 1}, Payload: []byte("v1")}
	event2 := projector.Event{ID: "evt-2", StreamID: "a", Seq: 2, Type: "set", Clock: projector.VectorClock{"a": 2}, Payload: []byte("v2")}
	event3 := projector.Event{
		ID:           "evt-3",
		StreamID:     "b",
		Seq:          1,
		Type:         "set",
		Clock:        projector.VectorClock{"a": 2, "b": 1},
		Dependencies: []projector.Ref{{StreamID: "a", Seq: 2}},
		Payload:      []byte("v3"),
	}
	event4 := projector.Event{ID: "evt-4", StreamID: "a", Seq: 3, Type: "set", Clock: projector.VectorClock{"a": 3}, Payload: []byte("v4")}

	firstHandler := &countHandler{}
	firstEngine := projector.New(projector.Config{
		CheckpointStore: &failingCheckpointStore{inner: fileStore, failAtWatermark: 3},
		Now:             fixedClock(),
	}, firstHandler.Handle)

	for _, event := range []projector.Event{event1, event2, event3} {
		if err := firstEngine.Ingest(ctx, event); err != nil {
			t.Fatalf("first run ingest %s: %v", event.ID, err)
		}
	}
	if err := firstEngine.Ingest(ctx, event4); err == nil || !strings.Contains(err.Error(), "simulated checkpoint write failure") {
		t.Fatalf("event4 checkpoint error = %v, want simulated failure", err)
	}
	firstHandler.mu.Lock()
	firstAppliedEvent4 := firstHandler.counts["evt-4"]
	firstHandler.mu.Unlock()
	if firstAppliedEvent4 != 1 {
		t.Fatalf("crash before checkpoint should still invoke handler once, count=%d", firstAppliedEvent4)
	}

	recoveredStore, err := projector.NewFileCheckpointStore(checkpointPath)
	if err != nil {
		t.Fatalf("recovered FileCheckpointStore: %v", err)
	}
	recoveredHandler := &countHandler{}
	recoveredEngine := projector.New(projector.Config{
		CheckpointStore: recoveredStore,
		Now:             fixedClock(),
	}, recoveredHandler.Handle)
	if err := recoveredEngine.Restore(ctx); err != nil {
		t.Fatalf("Restore: %v", err)
	}

	replayCases := []struct {
		event   projector.Event
		wantDup bool
	}{
		{event: event1, wantDup: true},
		{event: event2, wantDup: true},
		{event: event3, wantDup: true},
		{event: event4, wantDup: false},
		{event: event2, wantDup: true},
		{event: event4, wantDup: true},
	}
	for _, replayCase := range replayCases {
		err := recoveredEngine.Ingest(ctx, replayCase.event)
		if replayCase.wantDup {
			if !errors.Is(err, projector.ErrDuplicate) {
				t.Fatalf("replay %s error = %v, want ErrDuplicate", replayCase.event.ID, err)
			}
		} else if err != nil {
			t.Fatalf("replay uncommitted %s: %v", replayCase.event.ID, err)
		}
	}

	calls, refs, ids, counts := recoveredHandler.snapshot()
	if calls != 1 || len(ids) != 1 || ids[0] != "evt-4" {
		t.Fatalf("recovered handler calls=%d ids=%v refs=%v", calls, ids, refs)
	}
	if counts["evt-4"] != 1 {
		t.Fatalf("recovered evt-4 counts = %v", counts)
	}

	finalStore, err := projector.NewFileCheckpointStore(checkpointPath)
	if err != nil {
		t.Fatalf("final FileCheckpointStore: %v", err)
	}
	finalHandler := &countHandler{}
	finalEngine := projector.New(projector.Config{CheckpointStore: finalStore}, finalHandler.Handle)
	if err := finalEngine.Restore(ctx); err != nil {
		t.Fatalf("final Restore: %v", err)
	}
	if err := finalEngine.Ingest(ctx, event4); !errors.Is(err, projector.ErrDuplicate) {
		t.Fatalf("post-recovery duplicate event4 error = %v, want ErrDuplicate", err)
	}
	finalHandler.mu.Lock()
	finalCalls := finalHandler.calls
	finalHandler.mu.Unlock()
	if finalCalls != 0 {
		t.Fatalf("durable checkpoint must skip old event, handler calls=%d", finalCalls)
	}
}
