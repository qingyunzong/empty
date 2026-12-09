// Package txkv is an importable transactional key-value store built on
// intervallock and wal. Range scans hold shared interval/gap leases until the
// transaction finishes; point writes hold exclusive point leases and write
// before-image records to the rollback WAL.
package txkv

import (
	"context"
	"errors"
	"fmt"
	"os"
	"sync"
	"sync/atomic"
	"time"

	"prescreen.local/ps-bd3f929951/intervallock"
	"prescreen.local/ps-bd3f929951/wal"
)

var (
	// ErrClosed is returned when operations are used after Store.Close.
	ErrClosed = errors.New("txkv: store closed")
	// ErrTxFinished is returned when a method is used after completion.
	ErrTxFinished = errors.New("txkv: transaction already finished")
	// ErrTxCommitted is returned by Rollback after Commit.
	ErrTxCommitted = errors.New("txkv: transaction already committed")
	// ErrTxRolledBack is returned by Commit after Rollback.
	ErrTxRolledBack = errors.New("txkv: transaction already rolled back")
	// ErrEmptyKey is returned for an empty key.
	ErrEmptyKey = errors.New("txkv: empty key")
)

// ChangeKind describes one committed mutation.
type ChangeKind uint8

const (
	ChangePut ChangeKind = iota + 1
	ChangeDelete
)

// Change is a committed point mutation.
type Change struct {
	Kind  ChangeKind
	Key   string
	Value []byte
}

// CommitInfo is delivered to the optional commit observer before locks are
// released.
type CommitInfo struct {
	TxnID   string
	Changes []Change
}

// Options configures a Store.
type Options struct {
	CommitObserver func(CommitInfo)
}

// Option changes Store construction options.
type Option func(*Options)

// WithCommitObserver registers a callback invoked after the commit marker is
// durable and before the transaction's interval locks are released.
func WithCommitObserver(observer func(CommitInfo)) Option {
	return func(options *Options) {
		options.CommitObserver = observer
	}
}

// Store is a concurrent transactional key-value database.
type Store struct {
	dir     string
	data    *memTable
	locks   *intervallock.Manager
	log     *wal.Log
	options Options

	txSeq     atomic.Uint64
	closed    atomic.Bool
	closeOnce sync.Once
}

// Open recovers dir/wal.log and opens the live WAL and lock table.
func Open(dir string, options ...Option) (*Store, error) {
	opts := Options{}
	for _, option := range options {
		option(&opts)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, fmt.Errorf("txkv: create data directory: %w", err)
	}

	data := newMemTable()
	recoveryReport, err := wal.RecoverDir(
		dir,
		func(record wal.Record) error {
			switch record.Type {
			case wal.TypePut:
				data.put(record.Key, record.Value)
			case wal.TypeDelete:
				data.delete(record.Key)
			}
			return nil
		},
		func(record wal.Record) error {
			if record.OldExists {
				data.put(record.Key, record.OldValue)
			} else {
				data.delete(record.Key)
			}
			return nil
		},
	)
	if err != nil {
		return nil, fmt.Errorf("txkv: WAL recovery: %w", err)
	}

	log, err := wal.Open(dir)
	if err != nil {
		return nil, err
	}
	for _, txnID := range recoveryReport.InterruptedTxnIDs {
		if _, err := log.Rollback(txnID); err != nil {
			_ = log.Close()
			return nil, fmt.Errorf("txkv: mark interrupted transaction %s rolled back: %w", txnID, err)
		}
	}
	return &Store{
		dir:     dir,
		data:    data,
		locks:   intervallock.NewManager(),
		log:     log,
		options: opts,
	}, nil
}

// Begin starts a transaction. Transactions are not safe for concurrent use by
// multiple goroutines; use one Tx per goroutine.
func (s *Store) Begin() (*Tx, error) {
	if s.closed.Load() {
		return nil, ErrClosed
	}
	sequence := s.txSeq.Add(1)
	txnID := fmt.Sprintf("tx-%d-%d", time.Now().UnixNano(), sequence)
	return &Tx{
		db:      s,
		id:      txnID,
		state:   txActive,
		undo:    make([]undoEntry, 0),
		changes: make([]Change, 0),
	}, nil
}

// Locks exposes the interval lock table for observability and integration
// tests.
func (s *Store) Locks() *intervallock.Manager { return s.locks }

// Close closes the WAL and lock manager. Active transactions must be finished
// before Close.
func (s *Store) Close() error {
	var closeErr error
	s.closeOnce.Do(func() {
		s.closed.Store(true)
		closeErr = s.log.Close()
		_ = s.locks.Close()
	})
	return closeErr
}

// WithTx runs fn inside a transaction. It rolls back when fn returns an error
// and commits otherwise.
func (s *Store) WithTx(ctx context.Context, fn func(*Tx) error) error {
	tx, err := s.Begin()
	if err != nil {
		return err
	}
	defer func() {
		_ = tx.Rollback()
	}()
	if err := fn(tx); err != nil {
		return err
	}
	return tx.Commit()
}
