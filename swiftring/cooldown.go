package swiftring

import "time"

// Clock returns the current control-plane time. The default clock reads the
// wall clock; tests and deterministic control loops may inject a FakeClock.
type Clock func() time.Time

// FakeClock is a controllable Clock used to exercise min_part_hours without
// waiting real wall-clock time. It is safe for single-goroutine test use.
type FakeClock struct {
	now time.Time
}

// NewFakeClock starts a fake clock at start.
func NewFakeClock(start time.Time) *FakeClock {
	return &FakeClock{now: start}
}

// Now implements Clock.
func (c *FakeClock) Now() time.Time { return c.now }

// Clock returns the clock as a Clock value suitable for WithClock.
func (c *FakeClock) Clock() Clock { return c.Now }

// Advance moves the clock forward by d.
func (c *FakeClock) Advance(d time.Duration) { c.now = c.now.Add(d) }

// Set moves the clock to t.
func (c *FakeClock) Set(t time.Time) { c.now = t }

// SlotMove describes one replica slot changing device for a partition.
type SlotMove struct {
	// Replica is the matrix row / slot index within the partition.
	Replica int
	// From is the previous device ID (-1 for an unfilled fractional slot).
	From int
	// To is the new device ID.
	To int
}

// MoveEvent records that one partition was migrated during a rebalance round.
// Exactly one event is appended per migrated partition per Rebalance call.
type MoveEvent struct {
	// Round is the builder-local Rebalance sequence number (1-based; the
	// initial build is round 1 and emits no events).
	Round int
	// Partition is the migrated partition id.
	Partition int
	// At is the clock time at which the migration was applied.
	At time.Time
	// Forced is true when the migration bypassed the cooldown because the
	// partition referenced a device that had been completely removed.
	Forced bool
	// Moves lists the individual replica slot changes.
	Moves []SlotMove
}

// ChangedSlots returns the number of replica slots moved by this event.
func (e MoveEvent) ChangedSlots() int { return len(e.Moves) }

// CooldownViolation describes a breach of the min_part_hours lock invariant.
type CooldownViolation struct {
	Partition    int
	Round        int
	EventIndex   int
	Reason       string
	Gap          time.Duration
	MinPartHours time.Duration
}

// CooldownAudit is the result of replaying the full move log against the
// cooldown rule.
type CooldownAudit struct {
	// EventCount is the number of per-partition move events.
	EventCount int
	// SlotMoveCount is the total number of moved replica slots.
	SlotMoveCount int
	// Violations is empty when the lock invariant holds.
	Violations []CooldownViolation
	// OK reports whether no violation was found.
	OK bool
}

// AuditCooldown replays every recorded move and verifies that:
//
//   - each partition appears at most once per rebalance round (a partition is
//     never migrated twice in a single Rebalance);
//   - every non-forced move happens at least minPartHours after the previous
//     move of the same partition;
//   - forced moves (caused by a completely removed device) are the only moves
//     allowed inside the cooldown window, exactly as specified.
func (b *Builder) AuditCooldown() CooldownAudit {
	audit := CooldownAudit{OK: true}
	lastEvent := make(map[int]MoveEvent)
	roundPartition := make(map[int]map[int]bool)

	for index, event := range b.events {
		audit.EventCount++
		audit.SlotMoveCount += len(event.Moves)

		seen := roundPartition[event.Round]
		if seen == nil {
			seen = make(map[int]bool)
			roundPartition[event.Round] = seen
		}
		if seen[event.Partition] {
			audit.OK = false
			audit.Violations = append(audit.Violations, CooldownViolation{
				Partition:    event.Partition,
				Round:        event.Round,
				EventIndex:   index,
				Reason:       "partition migrated more than once in a single rebalance round",
				MinPartHours: b.minPartHours,
			})
		}
		seen[event.Partition] = true

		if previous, ok := lastEvent[event.Partition]; ok &&
			b.minPartHours > 0 && !event.Forced {
			gap := event.At.Sub(previous.At)
			if gap < b.minPartHours {
				audit.OK = false
				audit.Violations = append(audit.Violations, CooldownViolation{
					Partition:    event.Partition,
					Round:        event.Round,
					EventIndex:   index,
					Reason:       "non-forced move happened before min_part_hours elapsed",
					Gap:          gap,
					MinPartHours: b.minPartHours,
				})
			}
		}
		lastEvent[event.Partition] = event
	}
	return audit
}

// CooldownStatus reports the last move time and remaining lock for a partition
// at time now. A partition with no recorded move is always cooled.
func (b *Builder) CooldownStatus(partition int, now time.Time) (last time.Time, remaining time.Duration, cooled bool) {
	last, ok := b.lastMove[partition]
	if !ok || b.minPartHours <= 0 {
		return time.Time{}, 0, true
	}
	deadline := last.Add(b.minPartHours)
	if !now.Before(deadline) {
		return last, 0, true
	}
	return last, deadline.Sub(now), false
}
