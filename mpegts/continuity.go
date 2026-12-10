package mpegts

import "sync"

// ContinuityKind classifies a continuity-counter observation.
type ContinuityKind string

const (
	// ContinuityGap means an incrementing payload packet skipped one or more CC values.
	ContinuityGap ContinuityKind = "gap"
	// ContinuityDuplicate means a payload packet repeated the previous CC.
	ContinuityDuplicate ContinuityKind = "duplicate"
	// ContinuityDiscontinuity means the adaptation discontinuity flag reset the expected sequence.
	ContinuityDiscontinuity ContinuityKind = "discontinuity"
)

// ContinuityEvent describes one continuity-counter observation for a PID.
type ContinuityEvent struct {
	PID      PID
	Offset   int64
	Kind     ContinuityKind
	Previous byte
	Current  byte
	// Missing is the number of intermediate CC values implied by a gap.
	Missing int
	// Repeat is the consecutive duplicate count for this PID.
	Repeat int
}

type continuityState struct {
	last        byte
	initialized bool
	duplicates  int
}

// ContinuityTracker keeps per-PID continuity-counter state.
// A zero value is not usable; use NewContinuityTracker.
type ContinuityTracker struct {
	mu     sync.Mutex
	states map[PID]*continuityState
}

// NewContinuityTracker creates a concurrency-safe per-PID continuity tracker.
func NewContinuityTracker() *ContinuityTracker {
	return &ContinuityTracker{states: make(map[PID]*continuityState)}
}

// Check validates packet.ContinuityCounter against the previous packet of the same PID.
// The returned events are also stored on Packet.Continuity by stream decoders.
func (t *ContinuityTracker) Check(packet *Packet, offset int64) []ContinuityEvent {
	if t == nil || packet == nil {
		return nil
	}
	t.mu.Lock()
	defer t.mu.Unlock()

	state := t.states[packet.PID]
	if state == nil {
		state = &continuityState{}
		t.states[packet.PID] = state
	}

	current := packet.ContinuityCounter & 0x0f
	if !state.initialized {
		state.last = current
		state.initialized = true
		return nil
	}

	previous := state.last
	events := make([]ContinuityEvent, 0, 1)

	if packet.Adaptation != nil && packet.Adaptation.DiscontinuityIndicator {
		if current != expectedContinuity(previous, packet.AdaptationControl) {
			events = append(events, ContinuityEvent{
				PID: packet.PID, Offset: offset, Kind: ContinuityDiscontinuity,
				Previous: previous, Current: current,
				Missing: continuityDelta(previous, current) - 1,
			})
		}
		state.last = current
		state.duplicates = 0
		return events
	}

	if packet.AdaptationControl.HasPayload() {
		expected := (previous + 1) & 0x0f
		switch {
		case current == previous:
			state.duplicates++
			events = append(events, ContinuityEvent{
				PID: packet.PID, Offset: offset, Kind: ContinuityDuplicate,
				Previous: previous, Current: current, Repeat: state.duplicates,
			})
		case current != expected:
			delta := continuityDelta(previous, current)
			events = append(events, ContinuityEvent{
				PID: packet.PID, Offset: offset, Kind: ContinuityGap,
				Previous: previous, Current: current, Missing: delta - 1,
			})
			state.duplicates = 0
		default:
			state.duplicates = 0
		}
	} else if current != previous {
		// AFC=10 (adaptation only) is the legal non-incrementing case.
		events = append(events, ContinuityEvent{
			PID: packet.PID, Offset: offset, Kind: ContinuityGap,
			Previous: previous, Current: current,
			Missing: continuityDelta(previous, current),
		})
		state.duplicates = 0
	}

	state.last = current
	return events
}

// Reset removes all state for one PID.
func (t *ContinuityTracker) Reset(pid PID) {
	if t == nil {
		return
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	delete(t.states, pid)
}

// ResetAll removes all per-PID state.
func (t *ContinuityTracker) ResetAll() {
	if t == nil {
		return
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	t.states = make(map[PID]*continuityState)
}

func expectedContinuity(previous byte, control AdaptationControl) byte {
	if control.HasPayload() {
		return (previous + 1) & 0x0f
	}
	return previous & 0x0f
}

func continuityDelta(previous, current byte) int {
	return int((current - previous + 16) & 0x0f)
}
