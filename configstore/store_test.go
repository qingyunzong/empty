package configstore

import (
	"bytes"
	"errors"
	"fmt"
	"strconv"
	"sync"
	"testing"
	"time"
)

func newTestStore(tb testing.TB, opts ...Option) *Store {
	tb.Helper()
	store, err := Open(tb.TempDir(), opts...)
	if err != nil {
		tb.Fatalf("Open: %v", err)
	}
	tb.Cleanup(func() { _ = store.Close() })
	return store
}

func commitMust(tb testing.TB, store *Store, changes ...Change) uint64 {
	tb.Helper()
	version, err := store.Commit(changes)
	if err != nil {
		tb.Fatalf("Commit %+v: %v", changes, err)
	}
	return version
}

func requireValue(tb testing.TB, snapshot *Snapshot, path string, want string) {
	tb.Helper()
	got, ok, err := snapshot.Get(path)
	if err != nil {
		tb.Fatalf("GetVersion(%s): %v", path, err)
	}
	if !ok {
		tb.Fatalf("GetVersion(%s): value missing", path)
	}
	if string(got) != want {
		tb.Fatalf("GetVersion(%s) = %q, want %q", path, got, want)
	}
}

func TestParsePath(t *testing.T) {
	valid := map[string][]string{
		"":          {},
		"/":         {},
		"/a/b/c":    {"a", "b", "c"},
		"a/b":       {"a", "b"},
		"/a/b/":     {"a", "b"},
		"/config-x": {"config-x"},
	}
	for input, want := range valid {
		got, err := ParsePath(input)
		if err != nil {
			t.Fatalf("ParsePath(%q): %v", input, err)
		}
		if len(got) != len(want) {
			t.Fatalf("ParsePath(%q) = %v, want %v", input, got, want)
		}
		for i := range want {
			if got[i] != want[i] {
				t.Fatalf("ParsePath(%q) = %v, want %v", input, got, want)
			}
		}
	}

	invalid := []string{"/a//b", "/a/./b", "/a/../b", "//a", "/a/b/../c"}
	for _, input := range invalid {
		if _, err := ParsePath(input); !errors.Is(err, ErrInvalidPath) {
			t.Fatalf("ParsePath(%q) error = %v, want ErrInvalidPath", input, err)
		}
	}
}

func TestBatchAtomicSetDeleteAndVersionRead(t *testing.T) {
	store := newTestStore(t)

	versionOne := commitMust(t, store,
		Set("/a/scalar", []byte("a-value")),
		Set("/b/nested/key", []byte("b-value")),
		Set("/a", []byte("a-node-value")),
	)
	if versionOne != 1 {
		t.Fatalf("first version = %d, want 1", versionOne)
	}

	current := store.Current()
	if current.Version() != 1 {
		t.Fatalf("current version = %d", current.Version())
	}
	requireValue(t, current, "/a/scalar", "a-value")
	requireValue(t, current, "/b/nested/key", "b-value")
	requireValue(t, current, "/a", "a-node-value")

	aNode, err := current.Subtree("/a")
	if err != nil {
		t.Fatalf("Subtree(/a): %v", err)
	}
	if child, ok := aNode.Child("scalar"); !ok || child == nil {
		t.Fatal("Set at /a preserved its existing child")
	}

	versionZero, err := store.Version(0)
	if err != nil {
		t.Fatalf("Version(0): %v", err)
	}
	if _, ok, err := versionZero.Get("/a/scalar"); err != nil || ok {
		t.Fatalf("version 0 unexpectedly contains /a/scalar: ok=%v err=%v", ok, err)
	}

	versionTwo := commitMust(t, store,
		Set("/a/scalar", []byte("updated")),
		Delete("/b"),
		ClearValue("/a"),
	)
	if versionTwo != 2 {
		t.Fatalf("second version = %d, want 2", versionTwo)
	}

	current = store.Current()
	requireValue(t, current, "/a/scalar", "updated")
	if value, ok, err := current.Get("/a"); err != nil || ok {
		t.Fatalf("ClearValue(/a) left scalar value=%q ok=%v err=%v", value, ok, err)
	}
	if _, err := current.Subtree("/b"); !errors.Is(err, ErrPathNotFound) {
		t.Fatalf("Subtree(/b) after Delete = %v, want ErrPathNotFound", err)
	}
	if _, ok, err := current.Get("/b/nested/key"); err != nil || ok {
		t.Fatalf("deleted subtree still readable: ok=%v err=%v", ok, err)
	}

	oldSnapshot, err := store.Version(1)
	if err != nil {
		t.Fatalf("Version(1): %v", err)
	}
	requireValue(t, oldSnapshot, "/a/scalar", "a-value")
	requireValue(t, oldSnapshot, "/a", "a-node-value")
	requireValue(t, oldSnapshot, "/b/nested/key", "b-value")
}

func TestCommitRejectsInvalidBatchWithoutAdvancingVersion(t *testing.T) {
	store := newTestStore(t)
	commitMust(t, store, Set("/ok", []byte("yes")))
	before := store.Current().Version()

	_, err := store.Commit([]Change{
		Set("/valid", []byte("x")),
		Set("/bad//path", []byte("y")),
	})
	if !errors.Is(err, ErrInvalidPath) {
		t.Fatalf("Commit error = %v, want ErrInvalidPath", err)
	}
	if store.Current().Version() != before {
		t.Fatal("failed validation advanced the published version")
	}
	if _, ok, _ := store.Get("/valid"); ok {
		t.Fatal("invalid batch partially published its valid change")
	}
}

func TestConcurrentDifferentSubtrees(t *testing.T) {
	store := newTestStore(t, WithRetentionPolicy(RetentionPolicy{KeepLast: 100000}))
	const workers = 16
	const iterations = 50

	var waitGroup sync.WaitGroup
	errorCh := make(chan error, workers)
	for worker := 0; worker < workers; worker++ {
		waitGroup.Add(1)
		go func(worker int) {
			defer waitGroup.Done()
			prefix := fmt.Sprintf("/worker-%02d", worker)
			for iteration := 0; iteration < iterations; iteration++ {
				path := fmt.Sprintf("%s/key-%02d", prefix, iteration%10)
				value := []byte(fmt.Sprintf("w=%d i=%d", worker, iteration))
				if _, err := store.Commit([]Change{Set(path, value)}); err != nil {
					errorCh <- err
					return
				}
				got, ok, err := store.Get(path)
				if err != nil {
					errorCh <- err
					return
				}
				if !ok || !bytes.Equal(got, value) {
					errorCh <- fmt.Errorf("read %s = %q ok=%v", path, got, ok)
					return
				}
			}
		}(worker)
	}
	waitGroup.Wait()
	close(errorCh)
	for err := range errorCh {
		if err != nil {
			t.Fatal(err)
		}
	}

	if got := store.Current().Version(); got != workers*iterations {
		t.Fatalf("version = %d, want %d", got, workers*iterations)
	}
	if history := store.History(); len(history) != workers*iterations+1 {
		t.Fatalf("history entries = %d, want %d including initial version 0", len(history), workers*iterations+1)
	}
}

func TestConcurrentSnapshotReadsAreConsistentWithBatches(t *testing.T) {
	store := newTestStore(t, WithRetentionPolicy(RetentionPolicy{KeepLast: 100000}))
	const writers = 4
	const readers = 12
	const iterations = 100

	var writerWG, readerWG sync.WaitGroup
	errorCh := make(chan error, writers+readers)

	for writer := 0; writer < writers; writer++ {
		writerWG.Add(1)
		go func(writer int) {
			defer writerWG.Done()
			for i := 0; i < iterations; i++ {
				versionValue := strconv.Itoa(writer*iterations + i)
				_, err := store.Commit([]Change{
					Set(fmt.Sprintf("/pair/%d/a", writer), []byte(versionValue)),
					Set(fmt.Sprintf("/pair/%d/b", writer), []byte(versionValue)),
				})
				if err != nil {
					errorCh <- err
					return
				}
			}
		}(writer)
	}

	for reader := 0; reader < readers; reader++ {
		readerWG.Add(1)
		go func() {
			defer readerWG.Done()
			for i := 0; i < iterations*writers; i++ {
				snapshot := store.Current()
				for writer := 0; writer < writers; writer++ {
					a, okA, errA := snapshot.Get(fmt.Sprintf("/pair/%d/a", writer))
					b, okB, errB := snapshot.Get(fmt.Sprintf("/pair/%d/b", writer))
					if errA != nil || errB != nil {
						errorCh <- fmt.Errorf("read pair: %v %v", errA, errB)
						return
					}
					if okA != okB || (okA && !bytes.Equal(a, b)) {
						errorCh <- fmt.Errorf("torn pair in snapshot %d: a=%q(%v) b=%q(%v)",
							snapshot.Version(), a, okA, b, okB)
						return
					}
				}
			}
		}()
	}

	writerWG.Wait()
	readerWG.Wait()
	close(errorCh)
	for err := range errorCh {
		if err != nil {
			t.Fatal(err)
		}
	}
}

func TestRollbackCreatesNewMonotonicVersion(t *testing.T) {
	store := newTestStore(t, WithRetentionPolicy(RetentionPolicy{KeepLast: 100}))
	commitMust(t, store,
		Set("/config/a", []byte("old-a")),
		Set("/config/b", []byte("keep-b")),
	)
	commitMust(t, store,
		Set("/config/a", []byte("new-a")),
		Delete("/config/b"),
	)

	rollbackVersion, err := store.RollbackToVersion(1)
	if err != nil {
		t.Fatalf("RollbackToVersion: %v", err)
	}
	if rollbackVersion != 3 {
		t.Fatalf("rollback version = %d, want 3", rollbackVersion)
	}
	requireValue(t, store.Current(), "/config/a", "old-a")
	requireValue(t, store.Current(), "/config/b", "keep-b")

	versionTwo, err := store.Version(2)
	if err != nil {
		t.Fatalf("historical version 2 disappeared: %v", err)
	}
	requireValue(t, versionTwo, "/config/a", "new-a")
	if _, ok, _ := versionTwo.Get("/config/b"); ok {
		t.Fatal("rollback mutated historical version 2")
	}
}

func TestRetentionReclaimKeepsPinnedAndHeldSnapshot(t *testing.T) {
	dir := t.TempDir()
	store, err := Open(dir, WithRetentionPolicy(RetentionPolicy{KeepLast: 100}))
	if err != nil {
		t.Fatal(err)
	}

	for version := uint64(1); version <= 20; version++ {
		commitMust(t, store, Set("/seq", []byte(strconv.FormatUint(version, 10))))
	}

	oldSnapshot, err := store.Version(16)
	if err != nil {
		t.Fatalf("Version(16) before reclaim: %v", err)
	}
	if err := store.PinVersion(1); err != nil {
		t.Fatalf("PinVersion(1): %v", err)
	}
	store.SetRetentionPolicy(RetentionPolicy{KeepLast: 2})
	report, err := store.Reclaim()
	if err != nil {
		t.Fatalf("Reclaim: %v", err)
	}
	if !report.Compacted {
		t.Fatal("Reclaim did not compact WAL")
	}

	if _, err := store.Version(16); !errors.Is(err, ErrVersionNotFound) {
		t.Fatalf("Version(16) after reclaim error = %v, want ErrVersionNotFound", err)
	}
	if _, err := store.Version(1); err != nil {
		t.Fatalf("pinned version 1 was reclaimed: %v", err)
	}
	requireValue(t, oldSnapshot, "/seq", "16")
	requireValue(t, store.Current(), "/seq", "20")

	if err := store.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}

	reopened, err := Open(dir, WithRetentionPolicy(RetentionPolicy{KeepLast: 2}))
	if err != nil {
		t.Fatalf("reopen after reclaim: %v", err)
	}
	defer func() { _ = reopened.Close() }()
	if reopened.Current().Version() != 20 {
		t.Fatalf("reopened current = %d, want 20", reopened.Current().Version())
	}
	requireValue(t, reopened.Current(), "/seq", "20")
	if _, err := reopened.Version(1); err != nil {
		t.Fatalf("pinned version 1 not persisted by compaction: %v", err)
	}
	nextVersion := commitMust(t, reopened, Set("/seq", []byte("21")))
	if nextVersion != 21 {
		t.Fatalf("post-reopen version = %d, want 21", nextVersion)
	}
}

func TestRetentionAgePolicy(t *testing.T) {
	store := newTestStore(t, WithAutoReclaim(false))
	commitMust(t, store, Set("/a", []byte("old")))
	oldSnapshot := store.Current()

	store.SetRetentionPolicy(RetentionPolicy{MaxAge: time.Millisecond})
	time.Sleep(5 * time.Millisecond)
	commitMust(t, store, Set("/a", []byte("new")))

	report, err := store.Reclaim()
	if err != nil {
		t.Fatal(err)
	}
	if len(report.Removed) == 0 {
		t.Fatal("age-based retention did not remove expired version")
	}
	if _, err := store.Version(oldSnapshot.Version()); !errors.Is(err, ErrVersionNotFound) {
		t.Fatalf("old version error = %v, want ErrVersionNotFound", err)
	}
	requireValue(t, store.Current(), "/a", "new")
}

func TestDiskAmplificationAfterAggressiveReclaim(t *testing.T) {
	dir := t.TempDir()
	store, err := Open(dir, WithRetentionPolicy(RetentionPolicy{
		KeepLast:           1,
		WALCompactionBytes: 1 << 20,
	}))
	if err != nil {
		t.Fatal(err)
	}

	const keys = 256
	initialValue := bytes.Repeat([]byte("i"), 32)
	for key := 0; key < keys; key++ {
		commitMust(t, store, Set(fmt.Sprintf("/data/k%04d", key), initialValue))
	}

	largeValue := bytes.Repeat([]byte("x"), 2048)
	for iteration := 0; iteration < 800; iteration++ {
		key := iteration % keys
		commitMust(t, store, Set(fmt.Sprintf("/data/k%04d", key), largeValue))
	}

	report, err := store.Reclaim()
	if err != nil {
		t.Fatalf("final Reclaim: %v", err)
	}
	if !report.Compacted {
		t.Fatal("final reclaim did not compact")
	}
	stats := store.Stats()
	t.Logf("disk bytes=%d logical bytes=%d amplification=%.4f WAL=%d versions=%d",
		stats.DiskBytes, stats.LogicalBytes, stats.Amplification, stats.WALBytes, stats.RetainedVersions)
	if stats.LogicalBytes <= 0 {
		t.Fatal("logical bytes not measured")
	}
	if stats.Amplification > 1.5 {
		t.Fatalf("disk amplification = %.3f (disk=%d logical=%d)", stats.Amplification, stats.DiskBytes, stats.LogicalBytes)
	}
	if stats.DiskBytes > int64(1.5*float64(stats.LogicalBytes)) {
		t.Fatalf("disk bytes %d exceed 1.5x logical %d", stats.DiskBytes, stats.LogicalBytes)
	}

	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	reopened, err := Open(dir, WithRetentionPolicy(RetentionPolicy{KeepLast: 1}))
	if err != nil {
		t.Fatal(err)
	}
	defer func() { _ = reopened.Close() }()
	if reopened.Current().Version() != keys+800 {
		t.Fatalf("version after reopen = %d, want %d", reopened.Current().Version(), keys+800)
	}
	for key := 0; key < keys; key++ {
		got, ok, err := reopened.Get(fmt.Sprintf("/data/k%04d", key))
		if err != nil || !ok || len(got) != len(largeValue) {
			t.Fatalf("key %d after reopen: len=%d ok=%v err=%v", key, len(got), ok, err)
		}
	}
}
