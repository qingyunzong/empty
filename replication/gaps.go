package replication

import (
	"errors"
	"fmt"
	"sort"
	"sync"

	"prescreen.local/ps-8c115a2a69/gtidset"
)

// ErrGTIDAlreadyCommitted is returned when a scheduled GTID is already durable.
var ErrGTIDAlreadyCommitted = errors.New("replication: GTID already committed")

// GapTracker records durable gtid_executed intervals, known stream GTIDs and
// in-flight parallel workers. It is safe for concurrent worker use.
type GapTracker struct {
	mu       sync.RWMutex
	executed *gtidset.GtidSet
	known    *gtidset.GtidSet
	inFlight map[gtidset.GTID]struct{}
}

// NewGapTracker creates a tracker seeded with the replica's durable executed set.
func NewGapTracker(executed *gtidset.GtidSet) *GapTracker {
	if executed == nil {
		executed = gtidset.New()
	}
	return &GapTracker{
		executed: executed.Clone(),
		known:    executed.Clone(),
		inFlight: make(map[gtidset.GTID]struct{}),
	}
}

// Executed returns a normalized clone of the committed GTID set.
func (t *GapTracker) Executed() *gtidset.GtidSet {
	t.mu.RLock()
	defer t.mu.RUnlock()
	return t.executed.Clone()
}

// Known returns all GTIDs observed or scheduled by this tracker.
func (t *GapTracker) Known() *gtidset.GtidSet {
	t.mu.RLock()
	defer t.mu.RUnlock()
	return t.known.Clone()
}

// InFlight returns currently scheduled but not committed GTIDs in canonical order.
func (t *GapTracker) InFlight() []gtidset.GTID {
	t.mu.RLock()
	defer t.mu.RUnlock()
	return sortedGTIDs(t.inFlight)
}

// Schedule marks a GTID as dispatched to a parallel replay worker.
func (t *GapTracker) Schedule(gtid gtidset.GTID) error {
	if err := validateGTID(gtid); err != nil {
		return err
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.executed.ContainsGTID(gtid) {
		return fmt.Errorf("%w: %s", ErrGTIDAlreadyCommitted, gtid.String())
	}
	if err := t.known.AddGTID(gtid); err != nil {
		return err
	}
	t.inFlight[gtid] = struct{}{}
	return nil
}

// Commit records one worker commit. Out-of-order commits naturally create and
// later fill interval holes in the normalized executed set.
func (t *GapTracker) Commit(gtid gtidset.GTID) error {
	if err := validateGTID(gtid); err != nil {
		return err
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	if err := t.executed.AddGTID(gtid); err != nil {
		return err
	}
	if err := t.known.AddGTID(gtid); err != nil {
		return err
	}
	delete(t.inFlight, gtid)
	return nil
}

// Holes returns known GTIDs that have not yet been committed.
func (t *GapTracker) Holes() *gtidset.GtidSet {
	t.mu.RLock()
	defer t.mu.RUnlock()
	return t.known.Clone().Difference(t.executed)
}

// GapSnapshot is a serializable snapshot for crash recovery.
type GapSnapshot struct {
	Executed *gtidset.GtidSet
	Known    *gtidset.GtidSet
	InFlight []gtidset.GTID
}

// Snapshot captures executed intervals and unfinished worker transactions.
func (t *GapTracker) Snapshot() GapSnapshot {
	t.mu.RLock()
	defer t.mu.RUnlock()
	return GapSnapshot{
		Executed: t.executed.Clone(),
		Known:    t.known.Clone(),
		InFlight: sortedGTIDs(t.inFlight),
	}
}

// NewGapTrackerFromSnapshot restores a tracker after process restart.
func NewGapTrackerFromSnapshot(snapshot GapSnapshot) *GapTracker {
	tracker := NewGapTracker(snapshot.Executed)
	if snapshot.Known != nil {
		tracker.known = snapshot.Known.Clone()
		tracker.known.Add(tracker.executed)
	}
	for _, gtid := range snapshot.InFlight {
		_ = tracker.known.AddGTID(gtid)
		tracker.inFlight[gtid] = struct{}{}
	}
	return tracker
}

// RecoveryReport combines crash holes with the master handshake plan.
type RecoveryReport struct {
	Snapshot GapSnapshot
	Holes    *gtidset.GtidSet
	Plan     *ReplayPlan
}

// RecoverHandshake restores the tracker's current executed state into a fresh
// master handshake so every hole and in-flight transaction is selected again.
func RecoverHandshake(master *Master, tracker *GapTracker, replicaUUID gtidset.UUID) (*RecoveryReport, error) {
	if master == nil {
		return nil, errors.New("replication: nil master")
	}
	if tracker == nil {
		return nil, errors.New("replication: nil gap tracker")
	}

	snapshot := tracker.Snapshot()
	holes := tracker.Holes()
	plan, err := master.Handshake(HandshakeRequest{
		ReplicaUUID: replicaUUID,
		Executed:    tracker.Executed(),
	})
	if err != nil {
		return nil, err
	}
	return &RecoveryReport{
		Snapshot: snapshot,
		Holes:    holes,
		Plan:     plan,
	}, nil
}

// CommitPlan commits all pending planned events in stream order. A parallel
// worker pool may instead call Commit in its own completion order.
func CommitPlan(tracker *GapTracker, plan *ReplayPlan) error {
	if tracker == nil {
		return errors.New("replication: nil gap tracker")
	}
	if plan == nil {
		return errors.New("replication: nil replay plan")
	}
	for _, item := range plan.Pending {
		if err := tracker.Commit(item.GTID); err != nil {
			return err
		}
	}
	return nil
}

// Coordinator is an embeddable facade pairing one master stream with one
// replica's gap tracker.
type Coordinator struct {
	Master      *Master
	ReplicaUUID gtidset.UUID
	Tracker     *GapTracker
}

// NewCoordinator creates a coordinator with an initial gtid_executed set.
func NewCoordinator(master *Master, replicaUUID gtidset.UUID, executed *gtidset.GtidSet) *Coordinator {
	return &Coordinator{
		Master:      master,
		ReplicaUUID: replicaUUID,
		Tracker:     NewGapTracker(executed),
	}
}

// Handshake performs the master handshake using the tracker's committed set.
func (c *Coordinator) Handshake() (*ReplayPlan, error) {
	if c == nil {
		return nil, errors.New("replication: nil coordinator")
	}
	return c.Master.Handshake(HandshakeRequest{
		ReplicaUUID: c.ReplicaUUID,
		Executed:    c.Tracker.Executed(),
	})
}

// Commit records a parallel worker commit.
func (c *Coordinator) Commit(gtid gtidset.GTID) error {
	return c.Tracker.Commit(gtid)
}

// Holes returns the tracker's current replay holes.
func (c *Coordinator) Holes() *gtidset.GtidSet {
	return c.Tracker.Holes()
}

func validateGTID(gtid gtidset.GTID) error {
	if gtid.Sequence < gtidset.MinSequence || gtid.Sequence > gtidset.MaxSequence {
		return fmt.Errorf("replication: invalid GTID %s", gtid.String())
	}
	return nil
}

func sortedGTIDs(values map[gtidset.GTID]struct{}) []gtidset.GTID {
	result := make([]gtidset.GTID, 0, len(values))
	for gtid := range values {
		result = append(result, gtid)
	}
	sort.Slice(result, func(i, j int) bool {
		if comparison := result[i].UUID.Compare(result[j].UUID); comparison != 0 {
			return comparison < 0
		}
		return result[i].Sequence < result[j].Sequence
	})
	return result
}
