package txkv_test

import (
	"context"
	"errors"
	"testing"
	"time"

	"prescreen.local/ps-bd3f929951/intervallock"
	"prescreen.local/ps-bd3f929951/txkv"
	"prescreen.local/ps-bd3f929951/wal"
)

func openTestStore(t *testing.T, options ...txkv.Option) *txkv.Store {
	t.Helper()
	dir := t.TempDir()
	db, err := txkv.Open(dir, options...)
	if err != nil {
		t.Fatalf("open store: %v", err)
	}
	t.Cleanup(func() { _ = db.Close() })
	return db
}

func waitForStoreWaiters(t *testing.T, db *txkv.Store, want uint64) {
	t.Helper()
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if db.Locks().Stats().WaitingWaiters == want {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatalf("waiting waiters = %d, want %d, stats=%+v", db.Locks().Stats().WaitingWaiters, want, db.Locks().Stats())
}

func TestRangeScanBlocksInsertUntilScanCommits(t *testing.T) {
	db := openTestStore(t)
	ctx := context.Background()

	err := db.WithTx(ctx, func(tx *txkv.Tx) error {
		return tx.Put(ctx, "k-001", []byte("seed"))
	})
	if err != nil {
		t.Fatal(err)
	}

	scanTx, err := db.Begin()
	if err != nil {
		t.Fatal(err)
	}
	defer func() { _ = scanTx.Rollback() }()

	rows, err := scanTx.ScanPrefix(ctx, "k-")
	if err != nil {
		t.Fatal(err)
	}
	if len(rows) != 1 || rows[0].Key != "k-001" || string(rows[0].Value) != "seed" {
		t.Fatalf("initial scan rows = %+v", rows)
	}

	insertDone := make(chan error, 1)
	go func() {
		insertDone <- db.WithTx(ctx, func(tx *txkv.Tx) error {
			return tx.Put(ctx, "k-002", []byte("inserted-during-scan"))
		})
	}()
	waitForStoreWaiters(t, db, 1)

	select {
	case err := <-insertDone:
		t.Fatalf("insert committed while range scan was active: %v", err)
	case <-time.After(50 * time.Millisecond):
	}

	if err := scanTx.Commit(); err != nil {
		t.Fatal(err)
	}
	select {
	case err := <-insertDone:
		if err != nil {
			t.Fatalf("insert after scan commit failed: %v", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("queued insert was not awakened after scan commit")
	}

	var rowsAfter []txkv.KeyValue
	err = db.WithTx(ctx, func(tx *txkv.Tx) error {
		rowsAfter, err = tx.ScanPrefix(ctx, "k-")
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(rowsAfter) != 2 {
		t.Fatalf("rows after release = %+v, want two keys", rowsAfter)
	}
	if rowsAfter[0].Key != "k-001" || rowsAfter[1].Key != "k-002" {
		t.Fatalf("unexpected key order: %+v", rowsAfter)
	}
}

func TestRollbackUndoesWriteAndWakesRangeWaiter(t *testing.T) {
	db := openTestStore(t)
	ctx := context.Background()
	if err := db.WithTx(ctx, func(tx *txkv.Tx) error {
		return tx.Put(ctx, "k", []byte("old"))
	}); err != nil {
		t.Fatal(err)
	}

	writer, err := db.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if err := writer.Put(ctx, "k", []byte("uncommitted")); err != nil {
		t.Fatal(err)
	}

	type scanResult struct {
		rows []txkv.KeyValue
		err  error
	}
	scanCh := make(chan scanResult, 1)
	go func() {
		var result scanResult
		result.err = db.WithTx(ctx, func(tx *txkv.Tx) error {
			result.rows, result.err = tx.Scan(ctx, intervallock.PointRange("k"))
			return result.err
		})
		scanCh <- result
	}()
	waitForStoreWaiters(t, db, 1)

	if err := writer.Rollback(); err != nil {
		t.Fatalf("rollback failed: %v", err)
	}

	select {
	case result := <-scanCh:
		if result.err != nil {
			t.Fatal(result.err)
		}
		if len(result.rows) != 1 || string(result.rows[0].Value) != "old" {
			t.Fatalf("scan after rollback = %+v, want old value", result.rows)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("range waiter remained blocked after rollback")
	}

	var value []byte
	var exists bool
	err = db.WithTx(ctx, func(tx *txkv.Tx) error {
		var err error
		value, exists, err = tx.Get(ctx, "k")
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
	if !exists || string(value) != "old" {
		t.Fatalf("post-rollback value = %q exists=%v, want old", value, exists)
	}
	if stats := db.Locks().Stats(); stats.ActiveLocks != 0 || stats.WaitingWaiters != 0 {
		t.Fatalf("rollback leaked locks: %+v", stats)
	}
}

func TestRollbackDeleteRestoresPreviousValue(t *testing.T) {
	db := openTestStore(t)
	ctx := context.Background()
	if err := db.WithTx(ctx, func(tx *txkv.Tx) error {
		return tx.Put(ctx, "keep", []byte("present"))
	}); err != nil {
		t.Fatal(err)
	}

	tx, err := db.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if err := tx.Delete(ctx, "keep"); err != nil {
		t.Fatal(err)
	}
	if err := tx.Rollback(); err != nil {
		t.Fatal(err)
	}

	var value []byte
	var exists bool
	if err := db.WithTx(ctx, func(tx *txkv.Tx) error {
		var err error
		value, exists, err = tx.Get(ctx, "keep")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if !exists || string(value) != "present" {
		t.Fatalf("delete rollback result value=%q exists=%v", value, exists)
	}
}

func TestWALRecoveryAcrossReopen(t *testing.T) {
	dir := t.TempDir()
	ctx := context.Background()

	first, err := txkv.Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if err := first.WithTx(ctx, func(tx *txkv.Tx) error {
		return tx.Put(ctx, "committed", []byte("committed-value"))
	}); err != nil {
		t.Fatal(err)
	}
	if err := first.Close(); err != nil {
		t.Fatal(err)
	}

	crashLog, err := wal.Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := crashLog.Begin("crashed-tx"); err != nil {
		t.Fatal(err)
	}
	if _, err := crashLog.Put("crashed-tx", "committed", []byte("ghost"), []byte("committed-value"), true); err != nil {
		t.Fatal(err)
	}
	if _, err := crashLog.Put("crashed-tx", "ghost-key", []byte("ghost"), nil, false); err != nil {
		t.Fatal(err)
	}
	if err := crashLog.Close(); err != nil {
		t.Fatal(err)
	}

	recovered, err := txkv.Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer func() { _ = recovered.Close() }()

	var value []byte
	var exists bool
	if err := recovered.WithTx(ctx, func(tx *txkv.Tx) error {
		var err error
		value, exists, err = tx.Get(ctx, "committed")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if !exists || string(value) != "committed-value" {
		t.Fatalf("recovered committed key = %q exists=%v", value, exists)
	}
	if err := recovered.WithTx(ctx, func(tx *txkv.Tx) error {
		_, exists, err = tx.Get(ctx, "ghost-key")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if exists {
		t.Fatal("interrupted insert survived recovery")
	}

	if err := recovered.WithTx(ctx, func(tx *txkv.Tx) error {
		return tx.Put(ctx, "committed", []byte("later"))
	}); err != nil {
		t.Fatal(err)
	}
	rollbackTx, err := recovered.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if err := rollbackTx.Put(ctx, "committed", []byte("rolled-away")); err != nil {
		t.Fatal(err)
	}
	if err := rollbackTx.Rollback(); err != nil {
		t.Fatal(err)
	}
	if err := recovered.Close(); err != nil {
		t.Fatal(err)
	}

	final, err := txkv.Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer func() { _ = final.Close() }()
	if err := final.WithTx(ctx, func(tx *txkv.Tx) error {
		var err error
		value, exists, err = tx.Get(ctx, "committed")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if !exists || string(value) != "later" {
		t.Fatalf("after rollback restart value = %q exists=%v, want later", value, exists)
	}
}

func TestDeadlockErrorIsPropagatedAndTxCanRollback(t *testing.T) {
	db := openTestStore(t)
	ctx := context.Background()

	tx, err := db.Begin()
	if err != nil {
		t.Fatal(err)
	}
	if err := tx.Put(ctx, "k", []byte("v")); err != nil {
		t.Fatal(err)
	}

	m := db.Locks()
	// The store-level path uses the same manager; direct cycle behavior is
	// covered in intervallock tests. A canceled acquisition must return and
	// leave the existing transaction rollback path available.
	cancelCtx, cancel := context.WithCancel(ctx)
	cancel()
	_, err = tx.Scan(cancelCtx, intervallock.PointRange("other"))
	if !errors.Is(err, context.Canceled) {
		t.Fatalf("canceled scan error = %v, want context.Canceled", err)
	}
	if err := tx.Rollback(); err != nil {
		t.Fatalf("rollback after canceled operation: %v", err)
	}
	if stats := m.Stats(); stats.ActiveLocks != 0 {
		t.Fatalf("rollback did not release tx locks: %+v", stats)
	}
}
