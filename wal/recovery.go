package wal

import (
	"errors"
	"fmt"
	"path/filepath"
)

// RedoFunc applies a committed after-image to the recovered storage state.
type RedoFunc func(Record) error

// UndoFunc restores the previous image of an interrupted mutation.
type UndoFunc func(Record) error

// Report summarizes a recovery pass.
type Report struct {
	Records           []Record
	CommittedTxns     int
	RolledBackTxns    int
	InterruptedTxns   int
	InterruptedTxnIDs []string
	RedoneRecords     int
	UndoneRecords     int
	TruncatedTail     bool
}

// RecoverDir scans dir/wal.log, replays mutations from committed transactions
// in log order, and undoes mutation records from transactions without a
// terminal commit/rollback marker in reverse LSN order. Explicitly rolled
// back transactions are never replayed.
func RecoverDir(dir string, redo RedoFunc, undo UndoFunc) (*Report, error) {
	path := filepath.Join(dir, FileName)
	records, scanErr := ReadAll(path)
	report := &Report{Records: records}
	if scanErr != nil {
		if !errors.Is(scanErr, ErrTruncated) {
			return report, scanErr
		}
		report.TruncatedTail = true
	}

	outcome := make(map[string]Type)
	transactionOrder := make([]string, 0)
	for _, record := range records {
		if _, known := outcome[record.TxnID]; !known {
			outcome[record.TxnID] = 0
			transactionOrder = append(transactionOrder, record.TxnID)
		}
		switch record.Type {
		case TypeCommit:
			outcome[record.TxnID] = TypeCommit
		case TypeRollback:
			outcome[record.TxnID] = TypeRollback
		}
	}

	for _, txnID := range transactionOrder {
		switch outcome[txnID] {
		case TypeCommit:
			report.CommittedTxns++
		case TypeRollback:
			report.RolledBackTxns++
		default:
			report.InterruptedTxns++
			report.InterruptedTxnIDs = append(report.InterruptedTxnIDs, txnID)
		}
	}

	for _, record := range records {
		if outcome[record.TxnID] != TypeCommit {
			continue
		}
		if record.Type != TypePut && record.Type != TypeDelete {
			continue
		}
		if redo != nil {
			if err := redo(record); err != nil {
				return report, fmt.Errorf("wal: redo LSN %d: %w", record.LSN, err)
			}
		}
		report.RedoneRecords++
	}

	for i := len(records) - 1; i >= 0; i-- {
		record := records[i]
		if outcome[record.TxnID] != 0 {
			continue
		}
		if record.Type != TypePut && record.Type != TypeDelete {
			continue
		}
		if undo != nil {
			if err := undo(record); err != nil {
				return report, fmt.Errorf("wal: undo LSN %d: %w", record.LSN, err)
			}
		}
		report.UndoneRecords++
	}

	return report, nil
}
