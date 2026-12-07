package keyshared

// Barrier implements the RecentlyJoinedConsumers ordering guard. When a
// consumer joins, the dispatcher records the maximum already-dispatched
// position as its joinPosition. A message that (a) is routed to a recently
// joined consumer, (b) sits after that consumer's joinPosition, and
// (c) has an earlier same-key message still in flight at a *different*
// (previous-owner) consumer, must be withheld until the predecessor is
// acknowledged or redelivered. Once every pre-join message has drained,
// the consumer leaves the barrier set and dispatches freely.
type Barrier struct {
	joinPos map[string]int64
	tracker *AckTracker
}

// NewBarrier creates a Barrier backed by the given tracker.
func NewBarrier(tracker *AckTracker) *Barrier {
	return &Barrier{
		joinPos: make(map[string]int64),
		tracker: tracker,
	}
}

// Add marks consumerID as recently joined at the given joinPosition.
func (b *Barrier) Add(consumerID string, joinPosition int64) {
	b.joinPos[consumerID] = joinPosition
}

// Remove drops consumerID from the barrier set (e.g. on disconnect).
func (b *Barrier) Remove(consumerID string) {
	delete(b.joinPos, consumerID)
}

// ShouldBlock reports whether dispatching entryID (with the given key hash)
// to consumerID would violate per-key ordering across the ownership
// handover. Messages at or before the joinPosition are pre-join replays or
// redeliveries and always pass.
func (b *Barrier) ShouldBlock(consumerID string, keyHash uint32, entryID int64) bool {
	jp, ok := b.joinPos[consumerID]
	if !ok || entryID <= jp {
		return false
	}
	return b.tracker.HasForeignInflightBefore(keyHash, entryID, consumerID)
}

// Cleanup removes consumers whose pre-join backlog has fully drained; the
// barrier no longer applies to them.
func (b *Barrier) Cleanup() {
	for id, jp := range b.joinPos {
		if !b.tracker.HasInflightAtOrBefore(jp) {
			delete(b.joinPos, id)
		}
	}
}

// RecentlyJoined reports whether consumerID is still guarded by the barrier.
func (b *Barrier) RecentlyJoined(consumerID string) bool {
	_, ok := b.joinPos[consumerID]
	return ok
}

// JoinPosition returns the recorded join position for a consumer.
func (b *Barrier) JoinPosition(consumerID string) (int64, bool) {
	jp, ok := b.joinPos[consumerID]
	return jp, ok
}
