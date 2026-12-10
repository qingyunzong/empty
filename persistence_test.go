package mvcc

import (
	"os"
	"path/filepath"
	"testing"
)

func simulateCrash(idx *Index) {
	if idx.wal != nil {
		_ = idx.wal.sync()
		_ = idx.wal.close()
	}
	if idx.lock != nil {
		_ = idx.lock.Close()
	}
	idx.closed.Store(true)
}

func TestCloseAndReopen(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 100; i++ {
		if err := idx.Put([]byte("k"+itoa(i)), i); err != nil {
			t.Fatal(err)
		}
	}
	if err := idx.Delete("k50"); err != nil {
		t.Fatal(err)
	}
	if err := idx.Close(); err != nil {
		t.Fatal(err)
	}

	idx2, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	defer idx2.Close()
	for i := 0; i < 100; i++ {
		if i == 50 {
			if _, ok := idx2.Get("k50"); ok {
				t.Fatal("deleted key came back after reopen")
			}
			continue
		}
		if v, ok := idx2.GetString("k" + itoa(i)); !ok || v != itoa(i) {
			t.Fatalf("k%d = %q,%v", i, v, ok)
		}
	}
}

func TestWALRecoveryWithoutCheckpoint(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 50; i++ {
		if err := idx.Put("k"+itoa(i), i); err != nil {
			t.Fatal(err)
		}
	}
	_ = idx.Delete("k10")
	simulateCrash(idx)

	idx2, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	defer idx2.Close()
	for i := 0; i < 50; i++ {
		if i == 10 {
			if _, ok := idx2.Get("k10"); ok {
				t.Fatal("deleted key recovered as live")
			}
			continue
		}
		if v, ok := idx2.GetString("k" + itoa(i)); !ok || v != itoa(i) {
			t.Fatalf("k%d = %q,%v", i, v, ok)
		}
	}
}

func TestCheckpointPlusWALRecovery(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	if err := idx.Put("before", "a"); err != nil {
		t.Fatal(err)
	}
	if err := idx.Checkpoint(); err != nil {
		t.Fatal(err)
	}
	if err := idx.Put("after", "b"); err != nil {
		t.Fatal(err)
	}
	simulateCrash(idx)

	idx2, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	defer idx2.Close()
	if v, ok := idx2.GetString("before"); !ok || v != "a" {
		t.Fatalf("before = %q,%v", v, ok)
	}
	if v, ok := idx2.GetString("after"); !ok || v != "b" {
		t.Fatalf("after = %q,%v", v, ok)
	}
}

func TestReplaySkipsWALRecordsAlreadyInCheckpoint(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 20; i++ {
		if err := idx.Put("k"+itoa(i), "old"+itoa(i)); err != nil {
			t.Fatal(err)
		}
	}
	checkpointSeq := idx.Seq()
	if err := idx.Checkpoint(); err != nil {
		t.Fatal(err)
	}
	// Simulate a crash after the checkpoint rename but before WAL truncation:
	// the old records are still present even though the checkpoint has them.
	walPath := filepath.Join(dir, "WAL")
	f, err := os.OpenFile(walPath, os.O_APPEND|os.O_WRONLY, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	for seq := uint64(1); seq <= checkpointSeq; seq++ {
		key := "k" + itoa(int(seq-1))
		rec := encodeWALRecord(nil, seq, walPut, key, []byte("stale"+itoa(int(seq-1))))
		if _, err := f.Write(rec); err != nil {
			t.Fatal(err)
		}
	}
	_ = f.Close()
	simulateCrash(idx)

	idx2, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	defer idx2.Close()
	for i := 0; i < 20; i++ {
		if v, ok := idx2.GetString("k" + itoa(i)); !ok || v != "old"+itoa(i) {
			t.Fatalf("k%d = %q,%v; checkpoint state was overwritten", i, v, ok)
		}
	}
}

func TestCheckpointTempGarbageIsIgnored(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	if err := idx.Put("k", "v"); err != nil {
		t.Fatal(err)
	}
	if err := idx.Close(); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "SNAPSHOT.tmp"), []byte("garbage"), 0o600); err != nil {
		t.Fatal(err)
	}
	idx2, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	defer idx2.Close()
	if v, ok := idx2.GetString("k"); !ok || v != "v" {
		t.Fatalf("k = %q,%v", v, ok)
	}
}

func TestTornWALTailIsDiscarded(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 20; i++ {
		if err := idx.Put("k"+itoa(i), i); err != nil {
			t.Fatal(err)
		}
	}
	simulateCrash(idx)

	walPath := filepath.Join(dir, "WAL")
	f, err := os.OpenFile(walPath, os.O_APPEND|os.O_WRONLY, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	partial := encodeWALRecord(nil, idx.Seq()+1, walPut, "torn", []byte("value"))
	if _, err := f.Write(partial[:walHeaderSize+3]); err != nil {
		t.Fatal(err)
	}
	_ = f.Close()

	idx2, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	defer idx2.Close()
	if _, ok := idx2.Get("torn"); ok {
		t.Fatal("torn record was applied")
	}
	for i := 0; i < 20; i++ {
		if v, ok := idx2.GetString("k" + itoa(i)); !ok || v != itoa(i) {
			t.Fatalf("k%d = %q,%v", i, v, ok)
		}
	}
}

func TestBadWALChecksumIsDiscarded(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	if err := idx.Put("good", "1"); err != nil {
		t.Fatal(err)
	}
	simulateCrash(idx)

	walPath := filepath.Join(dir, "WAL")
	f, err := os.OpenFile(walPath, os.O_APPEND|os.O_WRONLY, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	rec := encodeWALRecord(nil, idx.Seq()+1, walPut, "bad", []byte("2"))
	rec[walHeaderSize] ^= 0xff
	if _, err := f.Write(rec); err != nil {
		t.Fatal(err)
	}
	_ = f.Close()

	idx2, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	defer idx2.Close()
	if _, ok := idx2.Get("bad"); ok {
		t.Fatal("corrupt record was applied")
	}
	if v, ok := idx2.GetString("good"); !ok || v != "1" {
		t.Fatalf("good = %q,%v", v, ok)
	}
}

func TestOpenLockExcludesSecondProcessView(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := Open(dir); err == nil {
		t.Fatal("second Open unexpectedly acquired the lock")
	}
	if err := idx.Close(); err != nil {
		t.Fatal(err)
	}
	idx2, err := Open(dir)
	if err != nil {
		t.Fatalf("Open after Close: %v", err)
	}
	_ = idx2.Close()
}

func TestReadOnly(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	if err := idx.Put("k", "v"); err != nil {
		t.Fatal(err)
	}
	if err := idx.Close(); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(filepath.Join(dir, "LOCK")); err != nil {
		t.Fatal(err)
	}
	ro, err := Open(dir, WithReadOnly(true))
	if err != nil {
		t.Fatal(err)
	}
	defer ro.Close()
	if v, ok := ro.GetString("k"); !ok || v != "v" {
		t.Fatalf("Get = %q,%v", v, ok)
	}
	if err := ro.Put("k", "new"); err == nil {
		t.Fatal("read-only Put succeeded")
	}
	if _, err := os.Stat(filepath.Join(dir, "LOCK")); !os.IsNotExist(err) {
		t.Fatal("read-only Open created a lock file")
	}
}

func TestPersistenceManyKeys(t *testing.T) {
	dir := t.TempDir()
	idx, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	const n = 5000
	for i := 0; i < n; i++ {
		if err := idx.Put("key"+itoa(i), "value"+itoa(i)); err != nil {
			t.Fatal(err)
		}
	}
	simulateCrash(idx)
	idx2, err := Open(dir, WithGCInterval(0))
	if err != nil {
		t.Fatal(err)
	}
	defer idx2.Close()
	if idx2.Len() != n {
		t.Fatalf("Len = %d, want %d", idx2.Len(), n)
	}
	for i := 0; i < n; i++ {
		if v, ok := idx2.GetString("key" + itoa(i)); !ok || v != "value"+itoa(i) {
			t.Fatalf("key%d = %q,%v", i, v, ok)
		}
	}
}

func itoa(i int) string {
	if i == 0 {
		return "0"
	}
	var b [20]byte
	p := len(b)
	for i > 0 {
		p--
		b[p] = byte('0' + i%10)
		i /= 10
	}
	return string(b[p:])
}
