package keyshared

import (
	"fmt"
	"sort"
)

// Interval is a closed range of contiguously acknowledged entry ids.
type Interval struct {
	Start int64
	End   int64
}

func (iv Interval) String() string { return fmt.Sprintf("[%d, %d]", iv.Start, iv.End) }

// InFlight describes one dispatched-but-unacknowledged message:
// its entry id, the hash of its key, and the consumer holding it.
type InFlight struct {
	EntryID    int64
	KeyHash    uint32
	ConsumerID string
	Key        string
}

// AckTracker tracks individually acknowledged positions as a compressed set
// of disjoint intervals, advances the MarkDeletePosition (the highest
// contiguously acknowledged entry), and indexes in-flight messages by
// consumer and by key hash.
type AckTracker struct {
	markDelete int64
	baseSet    bool
	intervals  []Interval // sorted, disjoint, all strictly above markDelete
	inflight   map[int64]InFlight
	byConsumer map[string]map[int64]struct{}
	byKey      map[uint32]map[int64]struct{}
}

// NewAckTracker creates a tracker whose MarkDeletePosition starts at -1
// (nothing acknowledged yet).
func NewAckTracker() *AckTracker {
	return &AckTracker{
		markDelete: -1,
		inflight:   make(map[int64]InFlight),
		byConsumer: make(map[string]map[int64]struct{}),
		byKey:      make(map[uint32]map[int64]struct{}),
	}
}

// EnsureBase anchors the cursor just below the first position the
// subscription will ever see. It only takes effect once, before any ack or
// in-flight state exists, so logs whose entry ids do not start at 0 still
// advance the MarkDeletePosition correctly.
func (t *AckTracker) EnsureBase(position int64) {
	if t.baseSet {
		return
	}
	t.baseSet = true
	t.markDelete = position
}

// Track registers a freshly dispatched message as in-flight.
func (t *AckTracker) Track(entryID int64, keyHash uint32, consumerID, key string) error {
	if _, ok := t.inflight[entryID]; ok {
		return fmt.Errorf("keyshared: entry %d already in flight", entryID)
	}
	t.inflight[entryID] = InFlight{EntryID: entryID, KeyHash: keyHash, ConsumerID: consumerID, Key: key}
	set, ok := t.byConsumer[consumerID]
	if !ok {
		set = make(map[int64]struct{})
		t.byConsumer[consumerID] = set
	}
	set[entryID] = struct{}{}
	kset, ok := t.byKey[keyHash]
	if !ok {
		kset = make(map[int64]struct{})
		t.byKey[keyHash] = kset
	}
	kset[entryID] = struct{}{}
	return nil
}

// Ack records an individual acknowledgement from consumerID for entryID,
// merges it into the compressed interval set, and advances the
// MarkDeletePosition past any contiguously acknowledged prefix.
func (t *AckTracker) Ack(consumerID string, entryID int64) error {
	m, ok := t.inflight[entryID]
	if !ok {
		return fmt.Errorf("keyshared: entry %d is not in flight", entryID)
	}
	if m.ConsumerID != consumerID {
		return fmt.Errorf("keyshared: entry %d is held by consumer %q, not %q", entryID, m.ConsumerID, consumerID)
	}
	t.removeInflight(m)
	t.insertInterval(entryID)
	t.advance()
	return nil
}

func (t *AckTracker) removeInflight(m InFlight) {
	delete(t.inflight, m.EntryID)
	if set, ok := t.byConsumer[m.ConsumerID]; ok {
		delete(set, m.EntryID)
		if len(set) == 0 {
			delete(t.byConsumer, m.ConsumerID)
		}
	}
	if kset, ok := t.byKey[m.KeyHash]; ok {
		delete(kset, m.EntryID)
		if len(kset) == 0 {
			delete(t.byKey, m.KeyHash)
		}
	}
}

func (t *AckTracker) insertInterval(e int64) {
	i := sort.Search(len(t.intervals), func(i int) bool { return t.intervals[i].Start > e })
	iv := Interval{Start: e, End: e}
	// Merge with the previous interval if adjacent or overlapping.
	if i > 0 && t.intervals[i-1].End >= e-1 {
		iv.Start = t.intervals[i-1].Start
		if t.intervals[i-1].End > iv.End {
			iv.End = t.intervals[i-1].End
		}
		i--
		t.intervals = append(t.intervals[:i], t.intervals[i+1:]...)
	}
	// Merge following intervals while adjacent or overlapping.
	for i < len(t.intervals) && t.intervals[i].Start <= iv.End+1 {
		if t.intervals[i].End > iv.End {
			iv.End = t.intervals[i].End
		}
		t.intervals = append(t.intervals[:i], t.intervals[i+1:]...)
	}
	t.intervals = append(t.intervals, Interval{})
	copy(t.intervals[i+1:], t.intervals[i:])
	t.intervals[i] = iv
}

func (t *AckTracker) advance() {
	for len(t.intervals) > 0 && t.intervals[0].Start <= t.markDelete+1 {
		if t.intervals[0].End > t.markDelete {
			t.markDelete = t.intervals[0].End
		}
		t.intervals = t.intervals[1:]
	}
}

// MarkDeletePosition returns the highest entry id such that it and every
// entry before it have been acknowledged. -1 means nothing acknowledged.
func (t *AckTracker) MarkDeletePosition() int64 { return t.markDelete }

// AckedIntervals returns a copy of the compressed set of acknowledged
// positions above the MarkDeletePosition (the "ack holes" complement).
func (t *AckTracker) AckedIntervals() []Interval {
	out := make([]Interval, len(t.intervals))
	copy(out, t.intervals)
	return out
}

// RemoveConsumer drops all in-flight entries held by consumerID and returns
// them in ascending entry order, so the caller can redeliver exactly those
// unacknowledged holes. Already-acked positions are untouched.
func (t *AckTracker) RemoveConsumer(consumerID string) []InFlight {
	set := t.byConsumer[consumerID]
	out := make([]InFlight, 0, len(set))
	for id := range set {
		out = append(out, t.inflight[id])
	}
	sort.Slice(out, func(i, j int) bool { return out[i].EntryID < out[j].EntryID })
	for _, m := range out {
		t.removeInflight(m)
	}
	return out
}

// HasForeignInflightBefore reports whether an entry with the same key hash,
// an id lower than entryID, and an owner other than consumerID is still
// in flight. This is the barrier predicate: a freshly joined consumer must
// not overtake same-key messages still held by the previous owner.
func (t *AckTracker) HasForeignInflightBefore(keyHash uint32, entryID int64, consumerID string) bool {
	for id := range t.byKey[keyHash] {
		if id < entryID && t.inflight[id].ConsumerID != consumerID {
			return true
		}
	}
	return false
}

// HasInflightAtOrBefore reports whether any in-flight entry has an id less
// than or equal to entryID.
func (t *AckTracker) HasInflightAtOrBefore(entryID int64) bool {
	for id := range t.inflight {
		if id <= entryID {
			return true
		}
	}
	return false
}

// InFlightOf returns the in-flight entry ids of one consumer, ascending.
func (t *AckTracker) InFlightOf(consumerID string) []int64 {
	set := t.byConsumer[consumerID]
	out := make([]int64, 0, len(set))
	for id := range set {
		out = append(out, id)
	}
	sort.Slice(out, func(i, j int) bool { return out[i] < out[j] })
	return out
}

// InFlightCount returns the total number of unacknowledged messages.
func (t *AckTracker) InFlightCount() int { return len(t.inflight) }
