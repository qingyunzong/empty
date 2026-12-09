package dedup

import (
	"errors"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

func testEntry(id string, seq uint64) Entry {
	return Entry{
		ID:        id,
		Seq:       seq,
		Offset:    int64(seq * 100),
		EndOffset: int64(seq*100 + 50),
		At:        time.Unix(0, int64(seq)*int64(time.Millisecond)),
		Receipt:   []byte("receipt-" + id),
	}
}

func TestSlidingTableLookupAdmitAndDuplicate(t *testing.T) {
	tbl := New(Options{MaxEntries: 10})
	if _, ok := tbl.Lookup("a"); ok {
		t.Fatal("empty table must miss")
	}
	tbl.Admit(testEntry("a", 1))
	tbl.Admit(testEntry("b", 2))
	if e, ok := tbl.Lookup("a"); !ok || e.Seq != 1 {
		t.Fatalf("lookup a = %+v ok=%v", e, ok)
	}
	// Duplicate admission keeps the first record.
	tbl.Admit(testEntry("a", 99))
	if e, _ := tbl.Lookup("a"); e.Seq != 1 {
		t.Fatalf("duplicate admit must not overwrite, got seq %d", e.Seq)
	}
	if tbl.Len() != 2 {
		t.Fatalf("len = %d, want 2", tbl.Len())
	}
	if tbl.LastSeq() != 2 {
		t.Fatalf("lastSeq = %d", tbl.LastSeq())
	}
	if tbl.WALEnd() != 250 {
		t.Fatalf("walEnd = %d, want 250", tbl.WALEnd())
	}
}

func TestSlidingTableCountWindowEviction(t *testing.T) {
	tbl := New(Options{MaxEntries: 3})
	for i := 1; i <= 5; i++ {
		tbl.Admit(testEntry(string(rune('a'+i-1)), uint64(i)))
	}
	if tbl.Len() != 3 {
		t.Fatalf("len = %d, want window 3", tbl.Len())
	}
	for _, id := range []string{"c", "d", "e"} {
		if _, ok := tbl.Lookup(id); !ok {
			t.Errorf("window must retain %q", id)
		}
	}
	for _, id := range []string{"a", "b"} {
		if _, ok := tbl.Lookup(id); ok {
			t.Errorf("oldest %q must be evicted", id)
		}
	}
	ids := tbl.IDs()
	if len(ids) != 3 || ids[0] != "c" || ids[2] != "e" {
		t.Fatalf("admission order = %v, want [c d e]", ids)
	}
}

func TestSlidingTableTTLEviction(t *testing.T) {
	now := time.Unix(1_000_000, 0)
	clock := func() time.Time { return now }
	tbl := New(Options{MaxEntries: 0, TTL: 10 * time.Millisecond, Now: clock})
	tbl.Admit(Entry{ID: "fresh", At: now})
	now = now.Add(5 * time.Millisecond)
	if _, ok := tbl.Lookup("fresh"); !ok {
		t.Fatal("entry within TTL must be visible")
	}
	now = now.Add(6 * time.Millisecond) // total 11ms
	if _, ok := tbl.Lookup("fresh"); ok {
		t.Fatal("expired entry must miss")
	}
	if tbl.Len() != 0 {
		t.Fatalf("expired entry should be reclaimed, len=%d", tbl.Len())
	}
}

func TestSlidingTableMiddleTTLExpiryKeepsOrder(t *testing.T) {
	now := time.Unix(2_000_000, 0)
	clock := func() time.Time { return now }
	tbl := New(Options{MaxEntries: 0, TTL: 10 * time.Millisecond, Now: clock})
	tbl.Admit(Entry{ID: "a", At: now})
	tbl.Admit(Entry{ID: "b", At: now.Add(-11 * time.Millisecond)})
	tbl.Admit(Entry{ID: "c", At: now})
	if _, ok := tbl.Lookup("b"); ok {
		t.Fatal("middle expired entry must miss")
	}
	if tbl.Len() != 2 {
		t.Fatalf("len=%d want 2", tbl.Len())
	}
	ids := tbl.IDs()
	if len(ids) != 2 || ids[0] != "a" || ids[1] != "c" {
		t.Fatalf("order after middle expiry = %v want [a c]", ids)
	}
	if _, ok := tbl.Lookup("a"); !ok {
		t.Fatal("a must remain")
	}
	if _, ok := tbl.Lookup("c"); !ok {
		t.Fatal("c must remain")
	}
	// Snapshot must only contain live entries in order.
	snap := tbl.Snapshot()
	if len(snap.Entries) != 2 || snap.Entries[0].ID != "a" || snap.Entries[1].ID != "c" {
		t.Fatalf("snapshot entries = %+v", snap.Entries)
	}
}

func TestSlidingTableConcurrentLookupAdmit(t *testing.T) {
	tbl := New(Options{MaxEntries: 10000})
	var wg sync.WaitGroup
	for g := 0; g < 16; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < 2000; i++ {
				id := "id-" + itoa((g*2000+i)%20000)
				if _, ok := tbl.Lookup(id); !ok {
					tbl.Admit(Entry{ID: id, Seq: uint64(g*2000 + i + 1)})
				}
			}
		}(g)
	}
	wg.Wait()
	if tbl.Len() > 10000 {
		t.Fatalf("window overflow len=%d", tbl.Len())
	}
}

func TestSnapshotRoundTrip(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "dedup.snapshot")

	tbl := New(Options{MaxEntries: 100})
	for i := 1; i <= 50; i++ {
		tbl.Admit(testEntry("req-"+itoa(i), uint64(i)))
	}
	if err := SaveSnapshot(path, tbl.Snapshot()); err != nil {
		t.Fatalf("SaveSnapshot: %v", err)
	}

	loaded, err := LoadSnapshot(path)
	if err != nil {
		t.Fatalf("LoadSnapshot: %v", err)
	}
	if loaded == nil || len(loaded.Entries) != 50 {
		t.Fatalf("snapshot entries = %v", loaded)
	}
	if loaded.LastSeq != 50 || loaded.EndOffset != 50*100+50 {
		t.Fatalf("checkpoint seq=%d end=%d", loaded.LastSeq, loaded.EndOffset)
	}
	if string(loaded.Entries[0].Receipt) != "receipt-req-1" {
		t.Fatalf("receipt not preserved: %q", loaded.Entries[0].Receipt)
	}

	restored := New(Options{MaxEntries: 100})
	restored.Restore(loaded)
	if restored.Len() != 50 {
		t.Fatalf("restored len = %d", restored.Len())
	}
	for i := 1; i <= 50; i++ {
		e, ok := restored.Lookup("req-" + itoa(i))
		if !ok {
			t.Fatalf("restored missing req-%d", i)
		}
		if e.Seq != uint64(i) || string(e.Receipt) != "receipt-req-"+itoa(i) {
			t.Fatalf("restored entry mismatch: %+v", e)
		}
	}
}

func TestLoadSnapshotMissingAndCorrupt(t *testing.T) {
	if snap, err := LoadSnapshot(filepath.Join(t.TempDir(), "nope.snap")); err != nil || snap != nil {
		t.Fatalf("missing snapshot => nil,nil got %v %v", snap, err)
	}
	dir := t.TempDir()
	path := filepath.Join(dir, "bad.snap")
	if err := os.WriteFile(path, []byte("DDSNAP1-garbage-bytes-here"), 0o644); err != nil {
		t.Fatal(err)
	}
	_, err := LoadSnapshot(path)
	if !errors.Is(err, ErrSnapshotCorrupt) {
		t.Fatalf("corrupt snapshot error = %v, want ErrSnapshotCorrupt", err)
	}

	// A valid snapshot with one flipped body byte must fail CRC.
	tbl := New(Options{})
	tbl.Admit(testEntry("x", 1))
	good := tbl.Snapshot()
	if err := SaveSnapshot(path, good); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	raw[20] ^= 0xFF
	if err := os.WriteFile(path, raw, 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := LoadSnapshot(path); !errors.Is(err, ErrSnapshotCorrupt) {
		t.Fatalf("flipped byte => %v", err)
	}
}

func TestRestoreTrimsToSmallerWindow(t *testing.T) {
	tbl := New(Options{MaxEntries: 1000})
	for i := 1; i <= 10; i++ {
		tbl.Admit(testEntry("id-"+itoa(i), uint64(i)))
	}
	snap := tbl.Snapshot()

	small := New(Options{MaxEntries: 3})
	small.Restore(snap)
	if small.Len() != 3 {
		t.Fatalf("restore must enforce smaller window, len=%d", small.Len())
	}
	ids := small.IDs()
	if ids[0] != "id-8" || ids[2] != "id-10" {
		t.Fatalf("trimmed window = %v", ids)
	}
}

func itoa(i int) string {
	if i == 0 {
		return "0"
	}
	var buf [20]byte
	pos := len(buf)
	for i > 0 {
		pos--
		buf[pos] = byte('0' + i%10)
		i /= 10
	}
	return string(buf[pos:])
}
