package wal_test

import (
	"bytes"
	"errors"
	"fmt"
	"path/filepath"
	"sync"
	"testing"

	"prescreen.local/ps-bd3f929951/wal"
)

func TestWALAppendReadRoundTripAndLSNResume(t *testing.T) {
	dir := t.TempDir()
	log, err := wal.Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := log.Begin("tx-1"); err != nil {
		t.Fatal(err)
	}
	if _, err := log.Put("tx-1", "key", []byte("value"), nil, false); err != nil {
		t.Fatal(err)
	}
	if _, err := log.Commit("tx-1"); err != nil {
		t.Fatal(err)
	}
	if err := log.Close(); err != nil {
		t.Fatal(err)
	}

	records, err := wal.ReadAll(filepath.Join(dir, wal.FileName))
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != 3 {
		t.Fatalf("len(records) = %d, want 3", len(records))
	}
	if records[0].Type != wal.TypeBegin || records[0].LSN != 1 {
		t.Fatalf("unexpected begin record: %+v", records[0])
	}
	if records[1].Type != wal.TypePut || records[1].Key != "key" || !bytes.Equal(records[1].Value, []byte("value")) {
		t.Fatalf("unexpected put record: %+v", records[1])
	}
	if records[2].Type != wal.TypeCommit || records[2].LSN != 3 {
		t.Fatalf("unexpected commit record: %+v", records[2])
	}

	reopened, err := wal.Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if lsn, err := reopened.Put("tx-2", "next", []byte("x"), nil, false); err != nil {
		t.Fatal(err)
	} else if lsn != 4 {
		t.Fatalf("resumed LSN = %d, want 4", lsn)
	}
	if err := reopened.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestRecoverCommittedRolledBackAndInterrupted(t *testing.T) {
	dir := t.TempDir()
	log, err := wal.Open(dir)
	if err != nil {
		t.Fatal(err)
	}

	mustAppend := func(name string, fn func() (uint64, error)) {
		t.Helper()
		if _, err := fn(); err != nil {
			t.Fatalf("%s: %v", name, err)
		}
	}

	mustAppend("committed begin", func() (uint64, error) { return log.Begin("committed") })
	mustAppend("committed put", func() (uint64, error) {
		return log.Put("committed", "a", []byte("one"), nil, false)
	})
	mustAppend("committed commit", func() (uint64, error) { return log.Commit("committed") })

	mustAppend("rolled begin", func() (uint64, error) { return log.Begin("rolled") })
	mustAppend("rolled update", func() (uint64, error) {
		return log.Put("rolled", "a", []byte("two"), []byte("one"), true)
	})
	mustAppend("rolled marker", func() (uint64, error) { return log.Rollback("rolled") })

	mustAppend("crashed update", func() (uint64, error) {
		return log.Put("crashed-update", "a", []byte("three"), []byte("one"), true)
	})
	mustAppend("crashed insert", func() (uint64, error) {
		return log.Put("crashed-insert", "b", []byte("new"), nil, false)
	})
	if err := log.Close(); err != nil {
		t.Fatal(err)
	}

	state := make(map[string][]byte)
	report, err := wal.RecoverDir(
		dir,
		func(record wal.Record) error {
			if record.Type == wal.TypePut {
				state[record.Key] = append([]byte(nil), record.Value...)
			}
			if record.Type == wal.TypeDelete {
				delete(state, record.Key)
			}
			return nil
		},
		func(record wal.Record) error {
			if record.OldExists {
				state[record.Key] = append([]byte(nil), record.OldValue...)
			} else {
				delete(state, record.Key)
			}
			return nil
		},
	)
	if err != nil {
		t.Fatal(err)
	}
	if string(state["a"]) != "one" {
		t.Fatalf("recovered a = %q, want one", state["a"])
	}
	if _, exists := state["b"]; exists {
		t.Fatal("interrupted insert must be undone")
	}
	if report.CommittedTxns != 1 || report.RolledBackTxns != 1 || report.InterruptedTxns != 2 {
		t.Fatalf("transaction counts = %+v", report)
	}
	if report.RedoneRecords != 1 || report.UndoneRecords != 2 {
		t.Fatalf("record counts = redone %d undone %d", report.RedoneRecords, report.UndoneRecords)
	}
}

func TestReadAllToleratesTruncatedTail(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, wal.FileName)
	log, err := wal.Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := log.Put("tx", "key", []byte("complete"), nil, false); err != nil {
		t.Fatal(err)
	}
	if err := log.Close(); err != nil {
		t.Fatal(err)
	}
	if err := wal.AppendRawFrame(path, []byte("TXWL")); err != nil {
		t.Fatal(err)
	}

	records, err := wal.ReadAll(path)
	if !errors.Is(err, wal.ErrTruncated) {
		t.Fatalf("ReadAll error = %v, want ErrTruncated", err)
	}
	if len(records) != 1 || records[0].Key != "key" {
		t.Fatalf("valid records = %+v", records)
	}

	report, err := wal.RecoverDir(dir, nil, nil)
	if err != nil {
		t.Fatalf("RecoverDir should tolerate tail: %v", err)
	}
	if !report.TruncatedTail || len(report.Records) != 1 {
		t.Fatalf("recovery report = %+v", report)
	}
}

func TestConcurrentWALAppends(t *testing.T) {
	dir := t.TempDir()
	log, err := wal.Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	const goroutines = 16
	const perGoroutine = 50
	var wg sync.WaitGroup
	errCh := make(chan error, goroutines)
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < perGoroutine; i++ {
				_, err := log.Put(
					fmt.Sprintf("tx-%d", g),
					fmt.Sprintf("key-%d", i),
					[]byte(fmt.Sprintf("value-%d-%d", g, i)),
					nil,
					false,
				)
				if err != nil {
					errCh <- err
					return
				}
			}
		}(g)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Error(err)
	}
	if err := log.Close(); err != nil {
		t.Fatal(err)
	}
	records, err := wal.ReadAll(filepath.Join(dir, wal.FileName))
	if err != nil {
		t.Fatal(err)
	}
	if len(records) != goroutines*perGoroutine {
		t.Fatalf("records = %d, want %d", len(records), goroutines*perGoroutine)
	}
	seenLSN := make(map[uint64]bool, len(records))
	for _, record := range records {
		if seenLSN[record.LSN] {
			t.Fatalf("duplicate LSN %d", record.LSN)
		}
		seenLSN[record.LSN] = true
	}
}
