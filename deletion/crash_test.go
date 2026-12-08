package deletion

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
)

// walRows decodes every intact frame in a WAL file, returning the union of row
// ids encoded up to the last fully valid record and the byte offset after it.
func walRows(t *testing.T, path string) (map[uint32]struct{}, int64) {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read wal: %v", err)
	}
	rows := make(map[uint32]struct{})
	pos := int64(walHeaderLen)
	for int(pos) < len(data) {
		rec, n, err := decodeWalRecord(data[pos:])
		if err != nil {
			break
		}
		if rec.flag == flagRows {
			decoded, derr := decodeRows(rec.payload)
			if derr != nil {
				t.Fatalf("decode rows at %d: %v", pos, derr)
			}
			for _, r := range decoded {
				rows[r] = struct{}{}
			}
		}
		pos += int64(n)
	}
	return rows, pos
}

func truncateWALAt(t *testing.T, path string, offset int64) {
	t.Helper()
	f, err := os.OpenFile(path, os.O_RDWR, 0o600)
	if err != nil {
		t.Fatalf("open for truncate: %v", err)
	}
	defer f.Close()
	if err := f.Truncate(offset); err != nil {
		t.Fatalf("truncate: %v", err)
	}
	if err := f.Sync(); err != nil {
		t.Fatalf("sync truncate: %v", err)
	}
}

func openWithStats(t *testing.T, dir string) (*Store, Stats, error) {
	t.Helper()
	s, err := Open(dir, nil)
	if err != nil {
		return nil, Stats{}, err
	}
	t.Cleanup(func() { _ = s.Close() })
	// Stats are computed inside recoverWAL but not returned by Open; re-derive by
	// reopening via the internal path once more is unnecessary because Open
	// already truncated. Instead expose them through a small helper below.
	return s, s.lastRecoveryStats(), nil
}

func TestTornTailRecoveryNoResurrection(t *testing.T) {
	dir := t.TempDir()
	// Five clean batches, then a sixth append that loses its last bytes.
	s, err := Open(dir, &Options{OpenWAL: tornWALFactory(6, 7)})
	if err != nil {
		t.Fatal(err)
	}
	const block = "rg-1"
	for batch := 0; batch < 6; batch++ {
		rows := []uint32{uint32(batch * 10), uint32(batch*10 + 1), uint32(batch*10 + 2)}
		if _, derr := s.DeleteMany(block, rows); derr != nil {
			if batch != 5 {
				t.Fatalf("batch %d unexpected error: %v", batch, derr)
			}
		}
	}
	walPath := filepath.Join(dir, DefaultWALName)
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	committed, goodOffset := walRows(t, walPath)
	info, err := os.Stat(walPath)
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() <= goodOffset {
		t.Fatalf("test setup: torn write did not land (size=%d good=%d)", info.Size(), goodOffset)
	}

	reopened, stats, err := openWithStats(t, dir)
	if err != nil {
		t.Fatalf("recovery failed: %v", err)
	}
	if !stats.TornTailTruncated {
		t.Fatal("expected torn-tail detection")
	}
	for row := range committed {
		if ok, _ := reopened.IsDeleted(block, row); !ok {
			t.Fatalf("committed row %d resurrected after torn-tail recovery", row)
		}
	}

	_, aligned := walRows(t, walPath)
	fi, err := os.Stat(walPath)
	if err != nil {
		t.Fatal(err)
	}
	if fi.Size() != aligned {
		t.Fatalf("WAL not aligned: size=%d lastGood=%d", fi.Size(), aligned)
	}

	seq, err := reopened.Delete(block, 999)
	if err != nil {
		t.Fatalf("post-recovery delete: %v", err)
	}
	if seq != stats.LastSeq+1 {
		t.Fatalf("seq = %d, want %d", seq, stats.LastSeq+1)
	}
}

func TestTornHeaderRecovery(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.DeleteMany("b", []uint32{1, 2, 3}); err != nil {
		t.Fatal(err)
	}
	walPath := filepath.Join(dir, DefaultWALName)
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	// Corrupt the magic, mimicking a crash while the very first bytes were
	// being written. No committed frame can be trusted, so recovery resets.
	data, err := os.ReadFile(walPath)
	if err != nil {
		t.Fatal(err)
	}
	data[0] ^= 0xFF
	if err := os.WriteFile(walPath, data, 0o600); err != nil {
		t.Fatal(err)
	}

	reopened, stats, err := openWithStats(t, dir)
	if err != nil {
		t.Fatalf("recovery should rebuild a torn header, got %v", err)
	}
	if !stats.TornTailTruncated {
		t.Fatal("expected a torn-header recovery")
	}
	fi, err := os.Stat(walPath)
	if err != nil {
		t.Fatal(err)
	}
	if fi.Size() != walHeaderLen {
		t.Fatalf("WAL not reset to header: size=%d", fi.Size())
	}
	if seq, err := reopened.Delete("b", 7); err != nil || seq != 1 {
		t.Fatalf("post-recovery seq=%d err=%v, want 1", seq, err)
	}
}

func TestMidFileCRCFailureIsFatal(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.DeleteMany("b", []uint32{1, 2, 3}); err != nil {
		t.Fatal(err)
	}
	if _, err := s.DeleteMany("b", []uint32{4, 5, 6}); err != nil {
		t.Fatal(err)
	}
	walPath := filepath.Join(dir, DefaultWALName)
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	data, err := os.ReadFile(walPath)
	if err != nil {
		t.Fatal(err)
	}
	// Corrupt the payload of the FIRST frame: recovery must refuse rather than
	// silently dropping a committed delete and resurrecting its rows.
	firstPayload := int64(walHeaderLen + recHeader)
	data[firstPayload] ^= 0xFF
	if err := os.WriteFile(walPath, data, 0o600); err != nil {
		t.Fatal(err)
	}

	if _, err := Open(dir, nil); !errors.Is(err, errCorruptRecord) {
		t.Fatalf("expected errCorruptRecord, got %v", err)
	}
}

func TestFaultInjectionLatchesStore(t *testing.T) {
	opts := &Options{
		OpenWAL: tornWALFactory(1, 9),
	}
	s := newTestStore(t, opts)
	if _, err := s.DeleteMany("b", []uint32{7, 8}); err == nil {
		t.Fatal("expected torn-write I/O failure to latch the store")
	}
	if _, err := s.Delete("b", 9); !errors.Is(err, errStoreFaulted) {
		t.Fatalf("expected faulted store, got %v", err)
	}

	dir := s.dir
	// Simulate abrupt power loss: drop the live handle without graceful close.
	s.mu.Lock()
	_ = s.wal.Close()
	s.closed = true
	s.mu.Unlock()
	reopened, stats, err := openWithStats(t, dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	if !stats.TornTailTruncated {
		t.Fatal("failed fsync should leave a truncatable tail")
	}
	for _, row := range []uint32{7, 8, 9} {
		if ok, _ := reopened.IsDeleted("b", row); ok {
			t.Fatalf("undurable row %d visible after reopen", row)
		}
	}
}
