package sflow

import "net"

// StreamKind separates the two independent per-data-source sequence
// number spaces (flow samples and counter samples each carry their own
// counter within an agent datagram).
type StreamKind uint8

const (
	KindFlow StreamKind = iota + 1
	KindCounter
)

// StreamKey identifies one sampled stream: the agent, its sub-agent,
// the data source and the kind of sample sequence.
type StreamKey struct {
	Agent    string // canonical net.IP string
	SubAgent uint32
	Source   DataSource
	Kind     StreamKind
}

// NewStreamKey builds a StreamKey, canonicalizing the agent IP.
func NewStreamKey(agent net.IP, subAgent uint32, source DataSource, kind StreamKind) StreamKey {
	return StreamKey{
		Agent:    agent.String(),
		SubAgent: subAgent,
		Source:   source,
		Kind:     kind,
	}
}

// SequenceEvent reports the result of processing one observed sequence
// number for a stream.
type SequenceEvent struct {
	Key        StreamKey
	Received   uint32
	Expected   uint32 // next in-order sequence number
	Lost       uint32 // gap size; 0 when in order
	Duplicate  bool   // sequence equals the last observed one
	OutOfOrder bool   // sequence is older than the last observed one
	Wrapped    bool   // a 32-bit wrap occurred between the two samples
}

// StreamReport is the cumulative statistics snapshot for a stream.
type StreamReport struct {
	Key         StreamKey
	Received    uint64
	Expected    uint32
	LastSeen    uint32
	LostPackets uint64
	Duplicates  uint64
	OutOfOrder  uint64
	Wraps       uint64
	Initialized bool
}

type streamState struct {
	last       uint32
	expected   uint32
	received   uint64
	lost       uint64
	duplicates uint64
	outOfOrder uint64
	wraps      uint64
	init       bool
}

// SequenceDetector tracks sFlow sequence numbers keyed by
// (AgentIP, SubAgentID, DataSource, stream kind) and detects gaps
// (loss), duplicates, reordering and 32-bit wraps.
type SequenceDetector struct {
	states map[StreamKey]*streamState
}

// NewSequenceDetector creates an empty detector.
func NewSequenceDetector() *SequenceDetector {
	return &SequenceDetector{states: make(map[StreamKey]*streamState)}
}

// Observe processes one sequence number and returns the classification
// event. Wrap arithmetic uses modular 32-bit subtraction so gaps across
// the 2^32 boundary are measured exactly.
func (d *SequenceDetector) Observe(key StreamKey, sequence uint32) SequenceEvent {
	st := d.states[key]
	if st == nil {
		st = &streamState{}
		d.states[key] = st
	}
	event := SequenceEvent{Key: key, Received: sequence}
	if !st.init {
		st.init = true
		st.last = sequence
		st.expected = sequence + 1
		st.received++
		event.Expected = st.expected
		return event
	}
	st.received++
	event.Expected = st.expected
	if sequence == st.last {
		st.duplicates++
		event.Duplicate = true
		return event
	}
	// An unsigned smaller value is either a replay of an older
	// sequence or a full 32-bit wrap. The modular delta
	// (sequence + 2^32 - last) distinguishes them: a forward delta
	// greater than half the space means sequence is actually older.
	if sequence < st.last {
		modular := uint64(sequence) + (1 << 32) - uint64(st.last)
		if modular > (1 << 31) {
			st.outOfOrder++
			event.OutOfOrder = true
			return event
		}
		st.wraps++
		event.Wrapped = true
	}
	delta := sequence - st.last
	if delta == 0 {
		st.duplicates++
		event.Duplicate = true
		return event
	}
	if delta > 1 {
		gap := delta - 1
		st.lost += uint64(gap)
		event.Lost = gap
	}
	st.last = sequence
	st.expected = sequence + 1
	event.Expected = st.expected
	return event
}

// ObserveDatagram classifies every sample in a datagram, returning one
// event per sample in datagram order.
func (d *SequenceDetector) ObserveDatagram(dg *Datagram) []SequenceEvent {
	events := make([]SequenceEvent, 0, len(dg.Samples))
	for _, sample := range dg.Samples {
		var kind StreamKind
		switch sample.(type) {
		case *FlowSample, *ExpandedFlowSample:
			kind = KindFlow
		case *CounterSample, *ExpandedCounterSample:
			kind = KindCounter
		default:
			continue
		}
		key := NewStreamKey(dg.AgentAddress, dg.SubAgentID, sample.Source(), kind)
		events = append(events, d.Observe(key, sample.Sequence()))
	}
	return events
}

// Report returns a copy of the cumulative statistics for a stream.
func (d *SequenceDetector) Report(key StreamKey) (StreamReport, bool) {
	st, ok := d.states[key]
	if !ok {
		return StreamReport{Key: key}, false
	}
	return StreamReport{
		Key:         key,
		Received:    st.received,
		Expected:    st.expected,
		LastSeen:    st.last,
		LostPackets: st.lost,
		Duplicates:  st.duplicates,
		OutOfOrder:  st.outOfOrder,
		Wraps:       st.wraps,
		Initialized: true,
	}, true
}

// Reports returns snapshots for all tracked streams.
func (d *SequenceDetector) Reports() []StreamReport {
	out := make([]StreamReport, 0, len(d.states))
	for key, st := range d.states {
		out = append(out, StreamReport{
			Key:         key,
			Received:    st.received,
			Expected:    st.expected,
			LastSeen:    st.last,
			LostPackets: st.lost,
			Duplicates:  st.duplicates,
			OutOfOrder:  st.outOfOrder,
			Wraps:       st.wraps,
			Initialized: true,
		})
	}
	return out
}
