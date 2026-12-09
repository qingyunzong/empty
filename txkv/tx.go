package txkv

import (
	"context"
	"fmt"
	"sync"

	"prescreen.local/ps-bd3f929951/intervallock"
)

type txState uint8

const (
	txActive txState = iota
	txCommitted
	txRolledBack
	txRollingBack
)

type undoEntry struct {
	key       string
	oldValue  []byte
	oldExists bool
}

// Tx is one transactional session. Range locks acquired by Scan remain held
// until Commit or Rollback, which is what makes repeated/range reads stable
// against concurrent point inserts.
type Tx struct {
	db    *Store
	id    string
	mu    sync.Mutex
	state txState

	locks      []*intervallock.Lock
	undo       []undoEntry
	changes    []Change
	walStarted bool
}

// ID returns the durable WAL/lock transaction identifier.
func (t *Tx) ID() string { return t.id }

// Scan acquires a shared interval/gap lock for r and returns the committed
// key/value pairs currently in r. The lock remains held until transaction
// completion.
func (t *Tx) Scan(ctx context.Context, r intervallock.Range) ([]KeyValue, error) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.state != txActive {
		return nil, ErrTxFinished
	}
	if !r.Valid() {
		return nil, intervallock.ErrInvalidRange
	}
	lock, err := t.db.locks.Acquire(ctx, t.id, r, intervallock.ModeShared)
	if err != nil {
		return nil, err
	}
	t.locks = append(t.locks, lock)
	return t.db.data.scan(r), nil
}

// ScanRange scans the half-open interval [start, end).
func (t *Tx) ScanRange(ctx context.Context, start, end string) ([]KeyValue, error) {
	return t.Scan(ctx, intervallock.HalfOpenRange(start, end))
}

// ScanPrefix scans every key with the given byte prefix.
func (t *Tx) ScanPrefix(ctx context.Context, prefix string) ([]KeyValue, error) {
	return t.Scan(ctx, intervallock.PrefixRange(prefix))
}

// Get reads one key through a shared point interval lock.
func (t *Tx) Get(ctx context.Context, key string) ([]byte, bool, error) {
	rows, err := t.Scan(ctx, intervallock.PointRange(key))
	if err != nil {
		return nil, false, err
	}
	if len(rows) == 0 {
		return nil, false, nil
	}
	return cloneBytes(rows[0].Value), true, nil
}

// Put writes a key after acquiring an exclusive point interval lock and
// appending a before-image WAL record.
func (t *Tx) Put(ctx context.Context, key string, value []byte) error {
	if key == "" {
		return ErrEmptyKey
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.state != txActive {
		return ErrTxFinished
	}

	lock, err := t.db.locks.Acquire(ctx, t.id, intervallock.PointRange(key), intervallock.ModeExclusive)
	if err != nil {
		return err
	}
	t.locks = append(t.locks, lock)

	oldValue, oldExists := t.db.data.get(key)
	if !t.walStarted {
		if _, err := t.db.log.Begin(t.id); err != nil {
			return fmt.Errorf("txkv: append begin: %w", err)
		}
		t.walStarted = true
	}
	if _, err := t.db.log.Put(t.id, key, value, oldValue, oldExists); err != nil {
		return fmt.Errorf("txkv: append put undo record: %w", err)
	}

	t.db.data.put(key, value)
	t.undo = append(t.undo, undoEntry{key: key, oldValue: oldValue, oldExists: oldExists})
	t.changes = append(t.changes, Change{Kind: ChangePut, Key: key, Value: cloneBytes(value)})
	return nil
}

// Delete removes a key after acquiring an exclusive point lock and logging the
// previous image. Deleting an absent key is a successful no-op.
func (t *Tx) Delete(ctx context.Context, key string) error {
	if key == "" {
		return ErrEmptyKey
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.state != txActive {
		return ErrTxFinished
	}

	lock, err := t.db.locks.Acquire(ctx, t.id, intervallock.PointRange(key), intervallock.ModeExclusive)
	if err != nil {
		return err
	}
	t.locks = append(t.locks, lock)

	oldValue, oldExists := t.db.data.get(key)
	if !oldExists {
		return nil
	}
	if !t.walStarted {
		if _, err := t.db.log.Begin(t.id); err != nil {
			return fmt.Errorf("txkv: append begin: %w", err)
		}
		t.walStarted = true
	}
	if _, err := t.db.log.Delete(t.id, key, oldValue, true); err != nil {
		return fmt.Errorf("txkv: append delete undo record: %w", err)
	}

	t.db.data.delete(key)
	t.undo = append(t.undo, undoEntry{key: key, oldValue: oldValue, oldExists: true})
	t.changes = append(t.changes, Change{Kind: ChangeDelete, Key: key})
	return nil
}

// Commit durably records the commit marker, publishes the commit observer
// snapshot, and releases all interval locks.
func (t *Tx) Commit() error {
	t.mu.Lock()
	defer t.mu.Unlock()
	switch t.state {
	case txCommitted:
		return ErrTxCommitted
	case txRolledBack:
		return ErrTxRolledBack
	case txRollingBack:
		return ErrTxFinished
	}

	if len(t.undo) > 0 {
		if _, err := t.db.log.Commit(t.id); err != nil {
			_ = t.rollbackLocked()
			return fmt.Errorf("txkv: append commit: %w", err)
		}
		if t.db.options.CommitObserver != nil {
			changes := append([]Change(nil), t.changes...)
			t.db.options.CommitObserver(CommitInfo{TxnID: t.id, Changes: changes})
		}
	}

	t.state = txCommitted
	t.releaseLocksLocked()
	return nil
}

// Rollback restores all in-memory before-images in reverse order, appends a
// durable rollback marker when the transaction wrote WAL records, and then
// releases every lock. The memory undo and log marker finish before waiters
// are awakened.
func (t *Tx) Rollback() error {
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.state == txRolledBack {
		return nil
	}
	if t.state == txCommitted {
		return ErrTxCommitted
	}
	return t.rollbackLocked()
}

func (t *Tx) rollbackLocked() error {
	t.state = txRollingBack
	for i := len(t.undo) - 1; i >= 0; i-- {
		entry := t.undo[i]
		if entry.oldExists {
			t.db.data.put(entry.key, entry.oldValue)
		} else {
			t.db.data.delete(entry.key)
		}
	}
	t.undo = nil
	t.changes = nil

	var rollbackErr error
	if t.walStarted {
		_, rollbackErr = t.db.log.Rollback(t.id)
	}

	t.state = txRolledBack
	t.releaseLocksLocked()
	if rollbackErr != nil {
		return fmt.Errorf("txkv: append rollback marker: %w", rollbackErr)
	}
	return nil
}

func (t *Tx) releaseLocksLocked() {
	t.db.locks.ReleaseTxn(t.id)
	t.locks = nil
}
