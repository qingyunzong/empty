package compilecache

import (
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

func TestFallbackToPreviousSnapshotAndReplayWAL(t *testing.T) {
	dir := t.TempDir()
	cache, err := Open(dir, WithSnapshotThreshold(0))
	if err != nil {
		t.Fatal(err)
	}
	if err := cache.Put("snapshot-key", []byte("old"), "h"); err != nil {
		t.Fatal(err)
	}
	if err := cache.Checkpoint(); err != nil {
		t.Fatal(err)
	}
	if err := cache.Put("wal-key", []byte("new"), "h2"); err != nil {
		t.Fatal(err)
	}
	if err := cache.Close(); err != nil {
		t.Fatal(err)
	}

	currentSnapshot := snapshotPath(dir)
	previousSnapshot := previousSnapshotPath(dir)
	if err := os.Rename(currentSnapshot, previousSnapshot); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(currentSnapshot, []byte("truncated-or-corrupt-snapshot"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(temporarySnapshotPath(dir), []byte("partial-temp"), 0o600); err != nil {
		t.Fatal(err)
	}

	recovered, err := Open(dir)
	if err != nil {
		t.Fatalf("Open with corrupt current snapshot and valid previous failed: %v", err)
	}
	defer recovered.Close()

	report := recovered.RecoveryReport()
	if !report.FellBackToPreviousSnapshot {
		t.Fatalf("expected previous snapshot fallback, report=%+v", report)
	}
	if !recovered.Has("snapshot-key") || !recovered.Has("wal-key") {
		t.Fatalf("snapshot/WAL state incomplete: snapshot=%v wal=%v",
			recovered.Has("snapshot-key"), recovered.Has("wal-key"))
	}
	if err := recovered.Validate(); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(dir, "snapshot.tmp")); !os.IsNotExist(err) {
		t.Fatalf("temporary snapshot was not removed: err=%v", err)
	}
}

func TestDurabilityFSyncRoundTrip(t *testing.T) {
	dir := t.TempDir()
	cache, err := Open(dir, WithDurability(DurabilityFSync), WithSnapshotThreshold(0))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 100; i++ {
		key := Key(fmt.Sprintf("fsync-%03d", i))
		if err := cache.Put(key, []byte("durable"), "header"); err != nil {
			t.Fatalf("Put %d: %v", i, err)
		}
	}
	if err := cache.Close(); err != nil {
		t.Fatal(err)
	}
	reopened, err := Open(dir, WithDurability(DurabilityFSync))
	if err != nil {
		t.Fatal(err)
	}
	defer reopened.Close()
	for i := 0; i < 100; i++ {
		key := Key(fmt.Sprintf("fsync-%03d", i))
		if !reopened.Has(key) {
			t.Fatalf("fsync entry %s missing", key)
		}
	}
	if err := reopened.Validate(); err != nil {
		t.Fatal(err)
	}
}
