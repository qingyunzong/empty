// Package replication simulates and coordinates GTID-based MySQL replication
// handshakes, binlog file pruning, event filtering and parallel replay gaps.
package replication

import (
	"fmt"

	"prescreen.local/ps-8c115a2a69/gtidset"
)

// EventType identifies the simulated binlog event kind.
type EventType string

const (
	// EventPreviousGTIDs is the Previous_gtids_log_event stored at a file head.
	EventPreviousGTIDs EventType = "Previous_gtids_log_event"
	// EventGTID is a Gtid_log_event carrying one transaction GTID.
	EventGTID EventType = "Gtid_log_event"
	// EventRotate marks a binlog rotation boundary.
	EventRotate EventType = "Rotate_log_event"
)

// Event is a minimal in-memory binlog event.
type Event struct {
	Type          EventType
	Position      int64
	GTID          gtidset.GTID
	PreviousGTIDs *gtidset.GtidSet
	ServerID      uint32
	Payload       []byte
}

// BinlogFile is one simulated binlog segment. PreviousGTIDs is the set written
// by the file's leading Previous_gtids_log_event.
type BinlogFile struct {
	Name           string
	PreviousGTIDs  *gtidset.GtidSet
	HeaderPosition int64
	EndPosition    int64
	Events         []Event
}

// HeaderEvent returns the Previous_gtids_log_event represented by this file.
func (f *BinlogFile) HeaderEvent() Event {
	return Event{
		Type:          EventPreviousGTIDs,
		Position:      f.HeaderPosition,
		PreviousGTIDs: f.PreviousGTIDs,
	}
}

// Transaction is a transaction used to construct a deterministic binlog stream.
type Transaction struct {
	GTID     gtidset.GTID
	ServerID uint32
	Payload  string
}

// BuildOptions controls deterministic binlog file construction.
type BuildOptions struct {
	FilePrefix             string
	StartFileNumber        int
	MaxTransactionsPerFile int
	FirstEventPosition     int64
	EventPositionStep      int64
}

// BuildFiles splits transactions into ordered binlog files and writes each
// file header's Previous_gtids set as the union of all earlier files.
func BuildFiles(transactions []Transaction, options BuildOptions) ([]*BinlogFile, *gtidset.GtidSet, error) {
	if options.MaxTransactionsPerFile <= 0 {
		options.MaxTransactionsPerFile = 4
	}
	if options.FilePrefix == "" {
		options.FilePrefix = "mysql-bin."
	}
	if options.StartFileNumber <= 0 {
		options.StartFileNumber = 1
	}
	if options.FirstEventPosition <= 0 {
		options.FirstEventPosition = 120
	}
	if options.EventPositionStep <= 0 {
		options.EventPositionStep = 64
	}

	previous := gtidset.New()
	files := make([]*BinlogFile, 0)

	for start := 0; start < len(transactions); start += options.MaxTransactionsPerFile {
		end := start + options.MaxTransactionsPerFile
		if end > len(transactions) {
			end = len(transactions)
		}
		chunk := transactions[start:end]
		fileNumber := options.StartFileNumber + len(files)
		file := &BinlogFile{
			Name:           fmt.Sprintf("%s%06d", options.FilePrefix, fileNumber),
			PreviousGTIDs:  previous.Clone(),
			HeaderPosition: 4,
		}

		position := options.FirstEventPosition
		for _, transaction := range chunk {
			if transaction.GTID.Sequence < gtidset.MinSequence || transaction.GTID.Sequence > gtidset.MaxSequence {
				return nil, nil, fmt.Errorf("replication: invalid transaction GTID %s", transaction.GTID.String())
			}
			file.Events = append(file.Events, Event{
				Type:     EventGTID,
				Position: position,
				GTID:     transaction.GTID,
				ServerID: transaction.ServerID,
				Payload:  []byte(transaction.Payload),
			})
			if err := previous.AddGTID(transaction.GTID); err != nil {
				return nil, nil, fmt.Errorf("replication: cannot record %s in Previous_gtids: %w", transaction.GTID.String(), err)
			}
			position += options.EventPositionStep + int64(len(transaction.Payload))
		}
		file.EndPosition = position
		files = append(files, file)
	}

	return files, previous, nil
}

// Master is a simulated MySQL master with available binlog files and its
// gtid_purged set.
type Master struct {
	ServerUUID  gtidset.UUID
	Files       []*BinlogFile
	PurgedGTIDs *gtidset.GtidSet
}

// NewMaster creates a master from already constructed files.
func NewMaster(serverUUID gtidset.UUID, files []*BinlogFile, purged *gtidset.GtidSet) *Master {
	if purged == nil {
		purged = gtidset.New()
	}
	return &Master{
		ServerUUID:  serverUUID,
		Files:       files,
		PurgedGTIDs: purged,
	}
}

// NewMasterFromTransactions builds one master with evenly segmented files.
func NewMasterFromTransactions(serverUUID gtidset.UUID, transactions []Transaction, maxTransactionsPerFile int) (*Master, error) {
	files, _, err := BuildFiles(transactions, BuildOptions{
		MaxTransactionsPerFile: maxTransactionsPerFile,
	})
	if err != nil {
		return nil, err
	}
	return NewMaster(serverUUID, files, gtidset.New()), nil
}

// PurgeFilesBefore removes the first fileIndex files from the available stream
// and records their GTIDs in gtid_purged. The remaining first file keeps its
// original Previous_gtids header, matching a binlog that existed before purge.
func (m *Master) PurgeFilesBefore(fileIndex int) error {
	if m == nil {
		return fmt.Errorf("replication: nil master")
	}
	if fileIndex < 0 || fileIndex > len(m.Files) {
		return fmt.Errorf("replication: purge index %d is outside [0, %d]", fileIndex, len(m.Files))
	}
	if m.PurgedGTIDs == nil {
		m.PurgedGTIDs = gtidset.New()
	}

	for i := 0; i < fileIndex; i++ {
		for _, event := range m.Files[i].Events {
			if event.Type != EventGTID {
				continue
			}
			if err := m.PurgedGTIDs.AddGTID(event.GTID); err != nil {
				return fmt.Errorf("replication: cannot purge %s: %w", event.GTID.String(), err)
			}
		}
	}
	m.Files = m.Files[fileIndex:]
	return nil
}

// MissingPurgedGTIDs returns master gtid_purged GTIDs absent from executed.
func (m *Master) MissingPurgedGTIDs(executed *gtidset.GtidSet) *gtidset.GtidSet {
	if m == nil || m.PurgedGTIDs == nil {
		return gtidset.New()
	}
	return m.PurgedGTIDs.Clone().Subtract(executed)
}
