package progress

import (
	"bytes"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"sync"
	"syscall"
	"testing"
)

func mustOpen(t *testing.T, dir string, opts ...Option) *Store {
	t.Helper()
	s, err := Open(dir, opts...)
	if err != nil {
		t.Fatalf("Open(%q): %v", dir, err)
	}
	return s
}

func assertRanges(t *testing.T, got, want []Range) {
	t.Helper()
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("ranges mismatch\ngot:  %+v\nwant: %+v", got, want)
	}
}

func seedRanges(t *testing.T, ranges []Range, opts ...Option) string {
	t.Helper()
	dir := t.TempDir()
	s := mustOpen(t, dir, opts...)
	for _, r := range ranges {
		if err := s.Report(r); err != nil {
			t.Fatalf("Report(%+v): %v", r, err)
		}
	}
	if err := s.Close(); err != nil {
		t.Fatalf("Close seed store: %v", err)
	}
	return dir
}

func TestReportMergeAndReopen(t *testing.T) {
	reports := []Range{
		{Start: 0, End: 10},
		{Start: 10, End: 20},
		{Start: 15, End: 30},
		{Start: 100, End: 110},
		{Start: 110, End: 120},
	}
	want := []Range{{Start: 0, End: 30}, {Start: 100, End: 120}}
	dir := seedRanges(t, reports)

	s := mustOpen(t, dir)
	assertRanges(t, s.Ranges(), want)
	if got := s.CompletedKeys(); got != 50 {
		t.Fatalf("CompletedKeys() = %d, want 50", got)
	}
	for _, key := range []int64{0, 29, 100, 119} {
		if !s.Contains(key) {
			t.Errorf("Contains(%d) = false", key)
		}
	}
	for _, key := range []int64{30, 99, 120} {
		if s.Contains(key) {
			t.Errorf("Contains(%d) = true", key)
		}
	}
	if stats := s.Stats(); stats.Updates != uint64(len(reports)) || stats.Recovery.Records != uint64(len(reports)) {
		t.Fatalf("unexpected stats: %+v", stats)
	}
	if err := s.Close(); err != nil {
		t.Fatalf("Close reopened store: %v", err)
	}

	s2 := mustOpen(t, dir)
	assertRanges(t, s2.CompletedRanges(), want)
	if err := s2.Close(); err != nil {
		t.Fatalf("Close second reopen: %v", err)
	}
}

func TestInvalidRangeRejected(t *testing.T) {
	s := mustOpen(t, t.TempDir())
	defer s.Close()

	for _, r := range []Range{{Start: 1, End: 1}, {Start: 2, End: 1}, {Start: 0, End: 0}} {
		if err := s.Report(r); !errors.Is(err, ErrInvalidRange) {
			t.Fatalf("Report(%+v) error = %v, want ErrInvalidRange", r, err)
		}
	}
	if got := s.RangeCount(); got != 0 {
		t.Fatalf("RangeCount() = %d after invalid reports", got)
	}

	if err := s.Report(Range{Start: -10, End: -2}); err != nil {
		t.Fatalf("negative key interval should be valid: %v", err)
	}
	if !s.Contains(-5) || s.Contains(-2) {
		t.Fatalf("negative interval containment incorrect: %+v", s.Ranges())
	}
}

func TestConcurrentReportsMatchNormalizedUnion(t *testing.T) {
	const reportCount = 4000
	reports := make([]Range, reportCount)
	for i := 0; i < reportCount; i++ {
		start := int64((i * 7919) % 50000)
		end := start + int64(1+(i%97))
		reports[i] = Range{Start: start, End: end}
	}
	want := NormalizeRanges(reports)

	dir := t.TempDir()
	s := mustOpen(t, dir)

	const workers = 12
	var wg sync.WaitGroup
	errCh := make(chan error, reportCount)
	for worker := 0; worker < workers; worker++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			for i := worker; i < reportCount; i += workers {
				if err := s.Report(reports[i]); err != nil {
					errCh <- fmt.Errorf("worker %d report %d: %w", worker, i, err)
					return
				}
			}
		}(worker)
	}
	wg.Wait()
	close(errCh)
	for err := range errCh {
		t.Fatal(err)
	}

	assertRanges(t, s.Ranges(), want)
	if got := s.CompletedKeys(); got != totalLength(want) {
		t.Fatalf("CompletedKeys() = %d, want %d", got, totalLength(want))
	}
	if err := s.Close(); err != nil {
		t.Fatalf("Close concurrent store: %v", err)
	}

	reopened := mustOpen(t, dir)
	assertRanges(t, reopened.Ranges(), want)
	if err := reopened.Close(); err != nil {
		t.Fatalf("Close reopened concurrent store: %v", err)
	}
}

func TestConcurrentDuplicateReportsCountKeysOnce(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)

	const workers = 16
	const perWorker = 500
	var wg sync.WaitGroup
	for worker := 0; worker < workers; worker++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < perWorker; i++ {
				if err := s.Report(Range{Start: 0, End: 1000}); err != nil {
					t.Errorf("duplicate report: %v", err)
					return
				}
			}
		}()
	}
	wg.Wait()

	assertRanges(t, s.Ranges(), []Range{{Start: 0, End: 1000}})
	if got := s.CompletedKeys(); got != 1000 {
		t.Fatalf("CompletedKeys() = %d, want 1000", got)
	}
	if stats := s.Stats(); stats.Updates != workers*perWorker {
		t.Fatalf("Updates = %d, want %d", stats.Updates, workers*perWorker)
	}
	if err := s.Close(); err != nil {
		t.Fatalf("Close duplicate store: %v", err)
	}

	reopened := mustOpen(t, dir)
	assertRanges(t, reopened.Ranges(), []Range{{Start: 0, End: 1000}})
	if err := reopened.Close(); err != nil {
		t.Fatalf("Close duplicate reopen: %v", err)
	}
}

func TestCorruptTailGarbageIsIgnoredAndRepaired(t *testing.T) {
	seed := []Range{{Start: 0, End: 10}, {Start: 100, End: 110}, {Start: 200, End: 210}, {Start: 300, End: 310}, {Start: 400, End: 410}}
	dir := seedRanges(t, seed)
	walPath := filepath.Join(dir, walFileName)

	f, err := os.OpenFile(walPath, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write(make([]byte, 23)); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	s := mustOpen(t, dir)
	rec := s.Stats().Recovery
	if rec.TornTailBytes != 23 || rec.TruncatedBytes != 23 {
		t.Fatalf("recovery = %+v, want 23 torn/truncated bytes", rec)
	}
	assertRanges(t, s.Ranges(), seed)

	if err := s.Add(500, 510); err != nil {
		t.Fatalf("Add after repair: %v", err)
	}
	if err := s.Close(); err != nil {
		t.Fatalf("Close repaired store: %v", err)
	}

	reopened := mustOpen(t, dir)
	assertRanges(t, reopened.Ranges(), append(append([]Range(nil), seed...), Range{Start: 500, End: 510}))
	if err := reopened.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestTornLastFrameIsTruncatedToValidPrefix(t *testing.T) {
	seed := []Range{{Start: 0, End: 10}, {Start: 100, End: 110}, {Start: 200, End: 210}, {Start: 300, End: 310}, {Start: 400, End: 410}}
	dir := seedRanges(t, seed)
	walPath := filepath.Join(dir, walFileName)

	info, err := os.Stat(walPath)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Truncate(walPath, info.Size()-17); err != nil {
		t.Fatal(err)
	}

	s := mustOpen(t, dir)
	rec := s.Stats().Recovery
	if rec.Records != 4 || rec.TruncatedBytes != 23 {
		t.Fatalf("recovery = %+v, want 4 records and 23 trailing bytes removed", rec)
	}
	assertRanges(t, s.Ranges(), seed[:4])
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	reopened := mustOpen(t, dir)
	assertRanges(t, reopened.Ranges(), seed[:4])
	if err := reopened.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestBadCRCLastFrameIsDiscarded(t *testing.T) {
	seed := []Range{{Start: 0, End: 10}, {Start: 100, End: 110}, {Start: 200, End: 210}, {Start: 300, End: 310}, {Start: 400, End: 410}}
	dir := seedRanges(t, seed)
	walPath := filepath.Join(dir, walFileName)

	raw, err := os.ReadFile(walPath)
	if err != nil {
		t.Fatal(err)
	}
	raw[len(raw)-walFrameSize] ^= 0xff
	if err := os.WriteFile(walPath, raw, 0o600); err != nil {
		t.Fatal(err)
	}

	s := mustOpen(t, dir)
	rec := s.Stats().Recovery
	if rec.CorruptFrames != 1 || rec.Records != 4 || rec.TruncatedBytes != walFrameSize {
		t.Fatalf("recovery = %+v, want one corrupt frame and four records", rec)
	}
	assertRanges(t, s.Ranges(), seed[:4])
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestSnapshotCompactionAndReopen(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	if _, err := s.Snapshot(); err != nil {
		t.Fatalf("empty Snapshot: %v", err)
	}
	for _, r := range []Range{{Start: 0, End: 10}, {Start: 10, End: 20}, {Start: 100, End: 110}} {
		if err := s.Report(r); err != nil {
			t.Fatal(err)
		}
	}
	snap, err := s.Snapshot()
	if err != nil {
		t.Fatalf("Snapshot after reports: %v", err)
	}
	want := []Range{{Start: 0, End: 20}, {Start: 100, End: 110}}
	assertRanges(t, snap, want)

	if info, err := os.Stat(filepath.Join(dir, snapshotFileName)); err != nil || info.Size() == 0 {
		t.Fatalf("snapshot file missing or empty: %v", err)
	}
	if stats := s.Stats(); stats.WALBytes != 0 {
		t.Fatalf("WALBytes after snapshot = %d, want 0", stats.WALBytes)
	}
	if err := s.Add(200, 210); err != nil {
		t.Fatal(err)
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}

	reopened := mustOpen(t, dir)
	assertRanges(t, reopened.Ranges(), []Range{{Start: 0, End: 20}, {Start: 100, End: 110}, {Start: 200, End: 210}})
	if err := reopened.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestAutomaticSnapshotCompaction(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir, WithSnapshotEvery(2))
	defer s.Close()

	for i := 0; i < 5; i++ {
		if err := s.Add(int64(i*10), int64(i*10+5)); err != nil {
			t.Fatal(err)
		}
	}
	stats := s.Stats()
	if stats.LastSnapshot.IsZero() {
		t.Fatal("automatic snapshot was not taken")
	}
	if stats.SnapshotError != nil {
		t.Fatalf("automatic snapshot error: %v", stats.SnapshotError)
	}
	assertRanges(t, s.Ranges(), []Range{
		{Start: 0, End: 5}, {Start: 10, End: 15}, {Start: 20, End: 25}, {Start: 30, End: 35}, {Start: 40, End: 45},
	})
}

const crashWorkerDirEnv = "PROGRESS_TEST_CRASH_DIR"

func TestCrashWorkerSIGKILL(t *testing.T) {
	dir := os.Getenv(crashWorkerDirEnv)
	if dir == "" {
		t.Skip("SIGKILL worker is only executed by TestSIGKILLRecovery")
	}

	s, err := Open(dir)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	for i := 0; i < 2000; i++ {
		start := int64(i * 7)
		if err := s.Add(start, start+5); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(3)
		}
	}
	_ = syscall.Kill(syscall.Getpid(), syscall.SIGKILL)
	select {}
}

func TestSIGKILLRecovery(t *testing.T) {
	if testing.Short() {
		t.Skip("SIGKILL recovery test")
	}
	dir := t.TempDir()
	cmd := exec.Command(os.Args[0], "-test.run=^TestCrashWorkerSIGKILL$", "-test.count=1")
	cmd.Env = append(os.Environ(), crashWorkerDirEnv+"="+dir)
	var output bytes.Buffer
	cmd.Stdout = &output
	cmd.Stderr = &output

	err := cmd.Run()
	if err == nil {
		t.Fatalf("crash worker exited normally; output: %s", output.String())
	}
	var exitErr *exec.ExitError
	if !errors.As(err, &exitErr) {
		t.Fatalf("worker error %v is not ExitError; output: %s", err, output.String())
	}
	waitStatus, ok := exitErr.ProcessState.Sys().(syscall.WaitStatus)
	if !ok || !waitStatus.Signaled() || waitStatus.Signal() != syscall.SIGKILL {
		t.Fatalf("worker termination = %v, want SIGKILL; output: %s", exitErr.ProcessState, output.String())
	}

	s := mustOpen(t, dir)
	want := make([]Range, 0, 2000)
	for i := 0; i < 2000; i++ {
		start := int64(i * 7)
		want = append(want, Range{Start: start, End: start + 5})
	}
	assertRanges(t, s.Ranges(), NormalizeRanges(want))
	if rec := s.Stats().Recovery; rec.Records != 2000 || rec.TruncatedBytes != 0 {
		t.Fatalf("crash recovery = %+v", rec)
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestSecondOpenWhileLockedFails(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	defer s.Close()

	other, err := Open(dir)
	if !errors.Is(err, ErrLocked) {
		if other != nil {
			_ = other.Close()
		}
		t.Fatalf("second Open error = %v, want ErrLocked", err)
	}
}

func TestMmapWALGrowthAcrossChunkBoundary(t *testing.T) {
	dir := t.TempDir()
	s := mustOpen(t, dir)
	const updates = walMapChunk/walFrameSize + 128
	for i := 0; i < updates; i++ {
		if err := s.Add(int64(i), int64(i+1)); err != nil {
			t.Fatalf("report %d: %v", i, err)
		}
	}
	if stats := s.Stats(); stats.Updates != updates {
		t.Fatalf("Updates = %d, want %d", stats.Updates, updates)
	}
	if err := s.Close(); err != nil {
		t.Fatalf("close growth store: %v", err)
	}

	reopened := mustOpen(t, dir)
	if rec := reopened.Stats().Recovery; rec.Records != updates {
		t.Fatalf("recovery records = %d, want %d (truncated=%d)", rec.Records, updates, rec.TruncatedBytes)
	}
	assertRanges(t, reopened.Ranges(), []Range{{Start: 0, End: updates}})
	if err := reopened.Close(); err != nil {
		t.Fatal(err)
	}
}
