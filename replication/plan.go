package replication

import (
	"errors"
	"fmt"

	"prescreen.local/ps-8c115a2a69/gtidset"
)

const (
	// CodeMasterHasPurgedRequiredGTIDs is MySQL error ER_MASTER_HAS_PURGED_REQUIRED_GTIDS.
	CodeMasterHasPurgedRequiredGTIDs = "ER_MASTER_HAS_PURGED_REQUIRED_GTIDS"
)

// ErrMasterHasPurgedRequiredGTIDs is the sentinel for the purged-GTID handshake failure.
var ErrMasterHasPurgedRequiredGTIDs = errors.New(CodeMasterHasPurgedRequiredGTIDs)

// HandshakeError describes a replication request that cannot be satisfied.
type HandshakeError struct {
	Code    string
	Missing *gtidset.GtidSet
}

func (e *HandshakeError) Error() string {
	return fmt.Sprintf("%s: master purged required GTIDs that the replica has not executed: %s", e.Code, e.Missing.String())
}

// Unwrap supports errors.Is(err, ErrMasterHasPurgedRequiredGTIDs).
func (e *HandshakeError) Unwrap() error {
	return ErrMasterHasPurgedRequiredGTIDs
}

// Decision explains why one event is included or filtered.
type Decision string

const (
	// DecisionReplay means the event must be replayed.
	DecisionReplay Decision = "replay"
	// DecisionSkipExecuted means its GTID is already in gtid_executed.
	DecisionSkipExecuted Decision = "skip_executed"
	// DecisionSkipLoop means its UUID matches the receiving replica server UUID.
	DecisionSkipLoop Decision = "skip_same_server_uuid_loop"
)

// HandshakeRequest is the replica state sent with an auto-positioning request.
type HandshakeRequest struct {
	ReplicaUUID gtidset.UUID
	Executed    *gtidset.GtidSet
}

// Location identifies a binlog file and byte position.
type Location struct {
	FileIndex int
	FileName  string
	Position  int64
}

// FileTrace records one reverse Previous_gtids comparison.
type FileTrace struct {
	Index           int
	Name            string
	PreviousMissing *gtidset.GtidSet
	Matched         bool
}

// SkippedFile describes a prefix file proven unnecessary by its boundary header.
type SkippedFile struct {
	Index         int
	Name          string
	PreviousGTIDs *gtidset.GtidSet
	Reason        string
}

// PlannedEvent is one event after handshake filtering.
type PlannedEvent struct {
	FileIndex       int
	FileName        string
	Position        int64
	Event           Event
	GTID            gtidset.GTID
	Decision        Decision
	Reason          string
	AlreadyExecuted bool
	Loopback        bool
}

// ReplayPlan is the deterministic result of a GTID handshake and stream planner.
type ReplayPlan struct {
	ReplicaUUID    gtidset.UUID
	Executed       *gtidset.GtidSet
	PruneStart     Location
	ReplayStart    *Location
	SkippedFiles   []SkippedFile
	BackwardTrace  []FileTrace
	Events         []PlannedEvent
	Pending        []PlannedEvent
	AvailableGTIDs *gtidset.GtidSet
	MissingGTIDs   *gtidset.GtidSet
	ReplayGTIDs    *gtidset.GtidSet
}

// PendingGTIDs returns the set of events selected for replay.
func (p *ReplayPlan) PendingGTIDs() *gtidset.GtidSet {
	if p == nil {
		return gtidset.New()
	}
	return p.ReplayGTIDs.Clone()
}

// Handshake validates purged GTIDs, prunes the old-file prefix using
// Previous_gtids, and filters the remaining event stream.
func (m *Master) Handshake(request HandshakeRequest) (*ReplayPlan, error) {
	if m == nil {
		return nil, errors.New("replication: nil master")
	}

	executed := request.Executed
	if executed == nil {
		executed = gtidset.New()
	}

	missingPurged := m.MissingPurgedGTIDs(executed)
	if !missingPurged.Empty() {
		return nil, &HandshakeError{
			Code:    CodeMasterHasPurgedRequiredGTIDs,
			Missing: missingPurged,
		}
	}

	pruneIndex, trace := m.findPruneStart(executed)
	plan := &ReplayPlan{
		ReplicaUUID:    request.ReplicaUUID,
		Executed:       executed.Clone(),
		PruneStart:     m.location(pruneIndex),
		BackwardTrace:  trace,
		AvailableGTIDs: gtidset.New(),
		MissingGTIDs:   gtidset.New(),
		ReplayGTIDs:    gtidset.New(),
	}

	boundaryName := ""
	if pruneIndex < len(m.Files) {
		boundaryName = m.Files[pruneIndex].Name
	}
	for i := 0; i < pruneIndex; i++ {
		file := m.Files[i]
		plan.SkippedFiles = append(plan.SkippedFiles, SkippedFile{
			Index:         i,
			Name:          file.Name,
			PreviousGTIDs: file.PreviousGTIDs.Clone(),
			Reason:        fmt.Sprintf("all GTIDs before boundary file %s are contained in replica gtid_executed", boundaryName),
		})
	}

	for fileIndex := pruneIndex; fileIndex < len(m.Files); fileIndex++ {
		file := m.Files[fileIndex]
		for _, event := range file.Events {
			if event.Type != EventGTID {
				continue
			}
			if err := plan.AvailableGTIDs.AddGTID(event.GTID); err != nil {
				return nil, fmt.Errorf("replication: invalid available event %s: %w", event.GTID.String(), err)
			}

			item := PlannedEvent{
				FileIndex:       fileIndex,
				FileName:        file.Name,
				Position:        event.Position,
				Event:           event,
				GTID:            event.GTID,
				AlreadyExecuted: executed.ContainsGTID(event.GTID),
				Loopback:        !request.ReplicaUUID.IsZero() && event.GTID.UUID == request.ReplicaUUID,
			}

			switch {
			case item.Loopback:
				item.Decision = DecisionSkipLoop
				item.Reason = "event UUID equals replica server_uuid; skipping reflected multi-source loop event"
			case item.AlreadyExecuted:
				item.Decision = DecisionSkipExecuted
				item.Reason = "GTID is already recorded in replica gtid_executed"
			default:
				item.Decision = DecisionReplay
				item.Reason = "GTID is missing from replica gtid_executed"
				if err := plan.ReplayGTIDs.AddGTID(event.GTID); err != nil {
					return nil, fmt.Errorf("replication: invalid replay event %s: %w", event.GTID.String(), err)
				}
				plan.Pending = append(plan.Pending, item)
				if plan.ReplayStart == nil {
					location := item.location()
					plan.ReplayStart = &location
				}
			}
			plan.Events = append(plan.Events, item)
		}
	}

	plan.MissingGTIDs = plan.AvailableGTIDs.Clone().Subtract(executed)
	if plan.ReplayStart == nil && pruneIndex < len(m.Files) {
		headerLocation := m.location(pruneIndex)
		plan.ReplayStart = &headerLocation
	}
	if plan.ReplayStart == nil {
		plan.ReplayStart = &Location{}
	}

	return plan, nil
}

func (m *Master) findPruneStart(executed *gtidset.GtidSet) (int, []FileTrace) {
	trace := make([]FileTrace, 0, len(m.Files))
	start := 0
	found := false

	for i := len(m.Files) - 1; i >= 0; i-- {
		file := m.Files[i]
		previous := file.PreviousGTIDs
		if previous == nil {
			previous = gtidset.New()
		}
		previousMissing := previous.Clone().Subtract(executed)
		matched := previousMissing.Empty()
		trace = append(trace, FileTrace{
			Index:           i,
			Name:            file.Name,
			PreviousMissing: previousMissing,
			Matched:         matched,
		})
		if matched && !found {
			start = i
			found = true
		}
	}

	return start, trace
}

func (m *Master) location(index int) Location {
	if index < 0 || index >= len(m.Files) {
		return Location{}
	}
	file := m.Files[index]
	return Location{FileIndex: index, FileName: file.Name, Position: file.HeaderPosition}
}

func (p PlannedEvent) location() Location {
	return Location{FileIndex: p.FileIndex, FileName: p.FileName, Position: p.Position}
}
