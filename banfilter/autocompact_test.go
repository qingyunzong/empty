package banfilter

import (
	"path/filepath"
	"testing"
	"time"
)

func TestAutoCompactionThreshold(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := filepath.Join(t.TempDir(), "store")

	f, err := Open(dir,
		WithClock(clk.now),
		withoutFSync(),
		WithSyncInterval(time.Millisecond),
		WithCompactAt(4096),
		WithBufferLimit(1024),
	)
	if err != nil {
		t.Fatal(err)
	}

	for i := 0; i < 200; i++ {
		if err := f.Ban(keyFor(i), time.Hour); err != nil {
			t.Fatal(err)
		}
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	// Give the background flusher a moment to run the threshold check.
	deadline := time.Now().Add(2 * time.Second)
	for f.wal.snapshotSize() == 0 && time.Now().Before(deadline) {
		time.Sleep(10 * time.Millisecond)
	}

	if f.wal.snapshotSize() == 0 {
		t.Fatal("expected an automatic snapshot once WAL crossed threshold")
	}
	if f.wal.size() >= 4096 {
		t.Fatalf("WAL should have been compacted, size=%d", f.wal.size())
	}
	if f.Len() != 200 {
		t.Fatalf("Len = %d, want 200 after auto-compaction", f.Len())
	}

	// Recovery from a compacted store must be exact.
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	g := reopen(t, dir, clk)
	defer g.Close()
	if g.Len() != 200 {
		t.Fatalf("recovered Len = %d, want 200", g.Len())
	}
	if !g.IsBanned(keyFor(199)) || g.IsBanned(keyFor(200)) {
		t.Fatal("recovered active set mismatch")
	}
}

func keyFor(i int) string {
	return "auto-" + itoa(i)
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
