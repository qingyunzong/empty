package wal_test

import (
	"bytes"
	"os"
	"path/filepath"
	"testing"

	"prescreen.local/ps-db91cd2230/wal"
)

func TestAppendReadRoundTrip(t *testing.T) {
	dir := t.TempDir()
	log, err := wal.Open(dir)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	records := []wal.Record{
		{Kind: wal.KindPrepare, TxnID: "txn-1", Timestamp: 100, Payload: []byte("branch-a")},
		{Kind: wal.KindCommit, TxnID: "txn-1", Timestamp: 101},
		{Kind: wal.KindPrepare, TxnID: "txn-2", Timestamp: 200, Payload: bytes.Repeat([]byte("x"), 5000)},
		{Kind: wal.KindAbort, TxnID: "txn-2", Timestamp: 201},
	}
	for _, rec := range records {
		if err := log.Append(rec); err != nil {
			t.Fatalf("append %s: %v", rec.TxnID, err)
		}
	}
	if err := log.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	reopened, err := wal.Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()
	got, err := reopened.ReadAll()
	if err != nil {
		t.Fatalf("readall: %v", err)
	}
	if len(got) != len(records) {
		t.Fatalf("expected %d records, got %d", len(records), len(got))
	}
	for i, want := range records {
		if got[i].Kind != want.Kind || got[i].TxnID != want.TxnID || got[i].Timestamp != want.Timestamp {
			t.Fatalf("record %d mismatch: got %+v want %+v", i, got[i], want)
		}
		if !bytes.Equal(got[i].Payload, want.Payload) {
			t.Fatalf("record %d payload mismatch", i)
		}
		if got[i].Seq == 0 {
			t.Fatalf("record %d seq not assigned", i)
		}
	}
}

func TestTornTailIgnored(t *testing.T) {
	dir := t.TempDir()
	log, err := wal.Open(dir)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	if err := log.Append(wal.Record{Kind: wal.KindCommit, TxnID: "good"}); err != nil {
		t.Fatalf("append: %v", err)
	}
	if err := log.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	path := filepath.Join(dir, "wal.log")
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatalf("open raw: %v", err)
	}
	// Simulate a crash mid-append: a valid length prefix claiming 100 bytes
	// followed by only a few payload bytes (no CRC, no full frame).
	torn := []byte{0, 0, 0, 100, 1, 2, 3, 4, 5}
	if _, err := f.Write(torn); err != nil {
		t.Fatalf("write torn: %v", err)
	}
	if err := f.Close(); err != nil {
		t.Fatalf("close raw: %v", err)
	}

	reopened, err := wal.Open(dir, wal.WithSync(false))
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()
	got, err := reopened.ReadAll()
	if err != nil {
		t.Fatalf("readall: %v", err)
	}
	if len(got) != 1 || got[0].TxnID != "good" {
		t.Fatalf("expected only the good record, got %+v", got)
	}
}

func TestCorruptCRCTailStopsReplay(t *testing.T) {
	dir := t.TempDir()
	log, err := wal.Open(dir)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	if err := log.Append(wal.Record{Kind: wal.KindCommit, TxnID: "first"}); err != nil {
		t.Fatalf("append first: %v", err)
	}
	if err := log.Append(wal.Record{Kind: wal.KindCommit, TxnID: "second"}); err != nil {
		t.Fatalf("append second: %v", err)
	}
	if err := log.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	path := filepath.Join(dir, "wal.log")
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read file: %v", err)
	}
	// Flip a payload byte in the last frame (last record's body is just before
	// its 4-byte CRC at EOF).
	raw[len(raw)-5] ^= 0xFF
	if err := os.WriteFile(path, raw, 0o644); err != nil {
		t.Fatalf("rewrite: %v", err)
	}

	reopened, err := wal.Open(dir, wal.WithSync(false))
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()
	got, err := reopened.ReadAll()
	if err != nil {
		t.Fatalf("readall: %v", err)
	}
	if len(got) != 1 || got[0].TxnID != "first" {
		t.Fatalf("expected replay to stop at corrupt tail with first record, got %+v", got)
	}
}

func TestConcurrentAppend(t *testing.T) {
	dir := t.TempDir()
	log, err := wal.Open(dir)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	defer log.Close()

	const writers = 16
	const perWriter = 50
	done := make(chan struct{}, writers)
	for w := 0; w < writers; w++ {
		go func(w int) {
			defer func() { done <- struct{}{} }()
			for i := 0; i < perWriter; i++ {
				if err := log.Append(wal.Record{
					Kind:    wal.KindPrepare,
					TxnID:   "concurrent",
					Payload: []byte{byte(w), byte(i)},
				}); err != nil {
					t.Errorf("concurrent append w=%d i=%d: %v", w, i, err)
					return
				}
			}
		}(w)
	}
	for w := 0; w < writers; w++ {
		<-done
	}
	got, err := log.ReadAll()
	if err != nil {
		t.Fatalf("readall: %v", err)
	}
	if len(got) != writers*perWriter {
		t.Fatalf("expected %d records, got %d", writers*perWriter, len(got))
	}
}
