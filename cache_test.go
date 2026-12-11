package compilecache

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"sync"
	"testing"
)

func openTestCache(t *testing.T, options ...Option) *Cache {
	t.Helper()
	cache, err := Open(t.TempDir(), options...)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	t.Cleanup(func() { _ = cache.Close() })
	return cache
}

func TestPutGetAndReopen(t *testing.T) {
	dir := t.TempDir()
	cache, err := Open(dir)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}

	entry := Entry{
		Key: "src-a",
		Index: Index{
			Artifact: "objects/src-a.o",
			Digest:   "sha256:abc",
			Size:     4096,
			Data:     []byte("artifact-index"),
		},
		Dependencies: []Key{"header-h", "header-h", "header-i"},
	}
	if err := cache.PutEntry(entry); err != nil {
		t.Fatalf("PutEntry: %v", err)
	}

	got, ok := cache.GetEntry("src-a")
	if !ok {
		t.Fatal("GetEntry returned false for existing key")
	}
	if got.Key != entry.Key || got.Index.Artifact != entry.Index.Artifact ||
		got.Index.Digest != entry.Index.Digest || got.Index.Size != entry.Index.Size {
		t.Fatalf("metadata mismatch: %+v", got.Index)
	}
	if !bytes.Equal(got.Index.Data, entry.Index.Data) {
		t.Fatalf("index data mismatch: %q", got.Index.Data)
	}
	if want := []Key{"header-h", "header-i"}; !reflect.DeepEqual(got.Dependencies, want) {
		t.Fatalf("dependencies = %v, want %v", got.Dependencies, want)
	}

	if err := cache.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	reopened, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()

	got, ok = reopened.GetEntry("src-a")
	if !ok {
		t.Fatal("entry missing after restart")
	}
	if !bytes.Equal(got.Index.Data, entry.Index.Data) ||
		!reflect.DeepEqual(got.Dependencies, []Key{"header-h", "header-i"}) {
		t.Fatalf("persisted entry mismatch: %+v", got)
	}
	if err := reopened.Validate(); err != nil {
		t.Fatalf("Validate after reopen: %v", err)
	}
	if stats := reopened.Stats(); stats.Entries != 1 || stats.DependencyEdges != 2 {
		t.Fatalf("unexpected stats: %+v", stats)
	}
}

func TestCascadeInvalidationAndRestart(t *testing.T) {
	dir := t.TempDir()
	cache, err := Open(dir)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}

	mustPut := func(key Key, data string, dependencies ...Key) {
		t.Helper()
		if err := cache.Put(key, []byte(data), dependencies...); err != nil {
			t.Fatalf("Put %s: %v", key, err)
		}
	}

	mustPut("A", "a-old", "H1")
	mustPut("B", "b-old", "A", "H2")
	mustPut("C", "c-old", "H1")
	mustPut("D", "d-valid", "H3")

	report, err := cache.InvalidateCascadeDetailed("H1")
	if err != nil {
		t.Fatalf("InvalidateCascadeDetailed: %v", err)
	}
	if want := []Key{"A", "B", "C"}; !reflect.DeepEqual(report.RemovedEntries, want) {
		t.Fatalf("removed = %v, want %v", report.RemovedEntries, want)
	}
	if want := []Key{"A", "B", "C", "H1"}; !reflect.DeepEqual(report.InvalidatedKeys, want) {
		t.Fatalf("invalidated = %v, want %v", report.InvalidatedKeys, want)
	}

	for _, key := range []Key{"A", "B", "C"} {
		if cache.Has(key) {
			t.Fatalf("invalidated entry %s is still readable", key)
		}
	}
	if !cache.Has("D") {
		t.Fatal("unrelated entry D was removed")
	}
	if data, ok := cache.Get("D"); !ok || string(data) != "d-valid" {
		t.Fatalf("D value = %q, ok=%v", data, ok)
	}
	if err := cache.Validate(); err != nil {
		t.Fatalf("Validate after cascade: %v", err)
	}

	if err := cache.Put("A", []byte("stale"), "H1"); !errors.Is(err, ErrDependencyInvalidated) {
		t.Fatalf("stale Put error = %v, want ErrDependencyInvalidated", err)
	}
	if cache.Has("A") {
		t.Fatal("rejected stale write became visible")
	}

	if err := cache.Put("A", []byte("a-new"), "H4"); err != nil {
		t.Fatalf("recompile A with new header: %v", err)
	}
	if data, ok := cache.Get("A"); !ok || string(data) != "a-new" {
		t.Fatalf("recompiled A not readable: %q %v", data, ok)
	}
	if cache.IsInvalidated("A") {
		t.Fatal("fresh Put did not clear the old entry-key tombstone")
	}

	if err := cache.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	reopened, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()

	if !reopened.Has("A") || !reopened.Has("D") {
		t.Fatal("valid recompiled/unrelated entries missing after restart")
	}
	for _, key := range []Key{"B", "C"} {
		if reopened.Has(key) {
			t.Fatalf("dirty entry %s survived restart", key)
		}
	}
	if !reopened.IsInvalidated("H1") {
		t.Fatal("header invalidation tombstone was lost")
	}
	if err := reopened.Validate(); err != nil {
		t.Fatalf("Validate after restart: %v", err)
	}

	if err := reopened.Put("A", []byte("stale-again"), "H1"); !errors.Is(err, ErrDependencyInvalidated) {
		t.Fatalf("post-restart stale Put error = %v", err)
	}
}

func TestTornWALTailIsTruncatedAndRecovered(t *testing.T) {
	dir := t.TempDir()
	cache, err := Open(dir)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	if err := cache.Put("good", []byte("value"), "header"); err != nil {
		t.Fatalf("Put: %v", err)
	}
	if err := cache.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	walFile, err := os.OpenFile(walPath(dir), os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		t.Fatalf("open WAL for corruption: %v", err)
	}
	tornTail := make([]byte, walHeaderSize+10)
	copy(tornTail[0:4], walMagic)
	tornTail[4] = walVersion
	tornTail[5] = kindPut
	binary.BigEndian.PutUint64(tornTail[8:16], 999)
	binary.BigEndian.PutUint32(tornTail[16:20], 1000)
	copy(tornTail[walHeaderSize:], []byte("partial-payload"))
	if _, err := walFile.Write(tornTail); err != nil {
		t.Fatalf("write torn tail: %v", err)
	}
	if err := walFile.Close(); err != nil {
		t.Fatalf("close corrupt WAL: %v", err)
	}

	recovered, err := Open(dir)
	if err != nil {
		t.Fatalf("Open with torn tail failed: %v", err)
	}
	report := recovered.RecoveryReport()
	if report.TruncatedTailBytes != int64(len(tornTail)) {
		t.Fatalf("truncated = %d bytes, want %d (report %+v)", report.TruncatedTailBytes, len(tornTail), report)
	}
	if data, ok := recovered.Get("good"); !ok || string(data) != "value" {
		t.Fatalf("good record lost after tail repair: %q %v", data, ok)
	}
	if err := recovered.Validate(); err != nil {
		t.Fatalf("Validate: %v", err)
	}
	if err := recovered.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	again, err := Open(dir)
	if err != nil {
		t.Fatalf("second reopen: %v", err)
	}
	defer again.Close()
	if again.RecoveryReport().TruncatedTailBytes != 0 {
		t.Fatalf("tail was not repaired: %+v", again.RecoveryReport())
	}
	if !again.Has("good") {
		t.Fatal("good entry missing after second reopen")
	}
}

func TestBadChecksumWALFrameIsDiscarded(t *testing.T) {
	dir := t.TempDir()
	cache := openTestCache(t)
	if err := cache.Put("before", []byte("yes")); err != nil {
		t.Fatal(err)
	}
	dir = cache.Dir()
	if err := cache.Close(); err != nil {
		t.Fatal(err)
	}

	badFrame := buildFrame(kindPut, 2, []byte("bad"))
	badFrame[len(badFrame)-1] ^= 0xff
	if err := os.WriteFile(walPath(dir), append(append([]byte(nil), mustReadWAL(t, dir)...), badFrame...), 0o600); err != nil {
		t.Fatal(err)
	}

	recovered, err := Open(dir)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	defer recovered.Close()
	if recovered.RecoveryReport().TruncatedTailBytes != int64(len(badFrame)) {
		t.Fatalf("bad frame truncation report: %+v", recovered.RecoveryReport())
	}
	if !recovered.Has("before") {
		t.Fatal("valid prefix record lost")
	}
}

func mustReadWAL(t *testing.T, dir string) []byte {
	t.Helper()
	data, err := os.ReadFile(walPath(dir))
	if err != nil {
		t.Fatal(err)
	}
	return data
}

func TestCheckpointSnapshotAndWALTruncation(t *testing.T) {
	dir := t.TempDir()
	cache, err := Open(dir, WithSnapshotThreshold(0))
	if err != nil {
		t.Fatal(err)
	}
	for _, key := range []Key{"a", "b"} {
		if err := cache.Put(key, []byte(string(key)), "h"); err != nil {
			t.Fatal(err)
		}
	}
	if err := cache.Checkpoint(); err != nil {
		t.Fatalf("Checkpoint: %v", err)
	}
	if info, err := os.Stat(snapshotPath(dir)); err != nil || info.Size() == 0 {
		t.Fatalf("snapshot missing or empty: info=%+v err=%v", info, err)
	}
	if info, err := os.Stat(walPath(dir)); err != nil || info.Size() != 0 {
		t.Fatalf("WAL not truncated: info=%+v err=%v", info, err)
	}
	if err := cache.Put("c", []byte("c"), "h2"); err != nil {
		t.Fatal(err)
	}
	if err := cache.Close(); err != nil {
		t.Fatal(err)
	}

	reopened, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer reopened.Close()
	for key, want := range map[Key]string{"a": "a", "b": "b", "c": "c"} {
		data, ok := reopened.Get(key)
		if !ok || string(data) != want {
			t.Fatalf("key %s = %q ok=%v", key, data, ok)
		}
	}
	report := reopened.RecoveryReport()
	if report.SnapshotSequence != 2 || report.ReplayedRecords != 1 {
		t.Fatalf("recovery report = %+v", report)
	}
	if err := reopened.Validate(); err != nil {
		t.Fatal(err)
	}
}

func TestAutomaticCheckpointWithSmallThreshold(t *testing.T) {
	dir := t.TempDir()
	cache, err := Open(dir, WithSnapshotThreshold(1))
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 20; i++ {
		if err := cache.Put(Key(fmt.Sprintf("key-%02d", i)), []byte("value")); err != nil {
			t.Fatalf("Put %d: %v", i, err)
		}
	}
	if err := cache.Close(); err != nil {
		t.Fatal(err)
	}
	reopened, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen after repeated checkpoints: %v", err)
	}
	defer reopened.Close()
	for i := 0; i < 20; i++ {
		key := Key(fmt.Sprintf("key-%02d", i))
		if !reopened.Has(key) {
			t.Fatalf("key %s lost", key)
		}
	}
}

func TestConcurrentPutGetInvalidateRace(t *testing.T) {
	dir := t.TempDir()
	cache, err := Open(dir, WithSnapshotThreshold(0))
	if err != nil {
		t.Fatal(err)
	}

	var writers sync.WaitGroup
	for worker := 0; worker < 12; worker++ {
		writers.Add(1)
		go func(worker int) {
			defer writers.Done()
			for i := 0; i < 1000; i++ {
				key := Key(fmt.Sprintf("source-%d-%05d", worker, i))
				dependency := Key(fmt.Sprintf("header-%02d", i%24))
				_ = cache.Put(key, []byte("index"), dependency)
				if i%13 == 0 {
					_, _ = cache.Invalidate(dependency)
				}
				_, _ = cache.GetEntry(key)
			}
		}(worker)
	}

	var readers sync.WaitGroup
	for reader := 0; reader < 8; reader++ {
		readers.Add(1)
		go func(reader int) {
			defer readers.Done()
			for i := 0; i < 3000; i++ {
				key := Key(fmt.Sprintf("source-%d-%05d", reader%12, i%1000))
				_, _ = cache.GetEntry(key)
				_ = cache.Stats()
			}
		}(reader)
	}

	writers.Wait()
	readers.Wait()

	if err := cache.Validate(); err != nil {
		t.Fatalf("Validate after concurrency: %v", err)
	}
	if err := cache.Close(); err != nil {
		t.Fatal(err)
	}

	reopened, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen concurrent state: %v", err)
	}
	defer reopened.Close()
	if err := reopened.Validate(); err != nil {
		t.Fatalf("Validate after concurrent restart: %v", err)
	}
}

func TestOpenRejectsSecondDirectoryLock(t *testing.T) {
	dir := t.TempDir()
	first, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()

	second, err := Open(dir)
	if err == nil {
		_ = second.Close()
		t.Fatal("second Open succeeded despite active lock")
	}
}

func TestCloseIsIdempotentAndBlocksAfterClose(t *testing.T) {
	cache := openTestCache(t)
	if err := cache.Close(); err != nil {
		t.Fatalf("first Close: %v", err)
	}
	if err := cache.Close(); err != nil {
		t.Fatalf("second Close: %v", err)
	}
	if err := cache.Put("x", []byte("y")); !errors.Is(err, ErrClosed) {
		t.Fatalf("Put after Close error = %v", err)
	}
}

func TestDirectoryLayoutFiles(t *testing.T) {
	dir := t.TempDir()
	cache, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	if err := cache.Put("x", []byte("y")); err != nil {
		t.Fatal(err)
	}
	if err := cache.Close(); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"LOCK", "wal.log"} {
		if _, err := os.Stat(filepath.Join(dir, name)); err != nil {
			t.Fatalf("expected %s: %v", name, err)
		}
	}
}
