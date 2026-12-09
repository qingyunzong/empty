package segmentpool

import (
	"bytes"
	"context"
	"fmt"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func testConfig(dir string) Config {
	return Config{
		Dir:            dir,
		SegmentSize:    8 * 1024,
		PoolTarget:     3,
		SpareWait:      50 * time.Millisecond,
		RefillInterval: 2 * time.Millisecond,
	}
}

func openTestPool(t *testing.T, cfg Config) (*Pool, RecoveryReport) {
	t.Helper()
	p, report, err := OpenWithRecovery(cfg)
	if err != nil {
		t.Fatalf("OpenWithRecovery: %v", err)
	}
	t.Cleanup(func() {
		if err := p.Close(); err != nil {
			t.Errorf("Close: %v", err)
		}
	})
	return p, report
}

func waitReady(t *testing.T, p *Pool, n int) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	if err := p.WaitForReady(ctx, n); err != nil {
		t.Fatalf("WaitForReady(%d): %v", n, err)
	}
}

func collectReplay(t *testing.T, p *Pool) []Record {
	t.Helper()
	var records []Record
	if err := p.Replay(func(r Record) error {
		records = append(records, Record{Segment: r.Segment, Offset: r.Offset, Payload: append([]byte(nil), r.Payload...)})
		return nil
	}); err != nil {
		t.Fatalf("Replay: %v", err)
	}
	return records
}

func TestAppendRolloverReplayRestart(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	p, report := openTestPool(t, cfg)
	if !report.Empty() {
		t.Fatalf("fresh open reported recovery work: %+v", report)
	}
	waitReady(t, p, cfg.PoolTarget)

	for i := 0; i < 10; i++ {
		if _, err := p.Append([]byte(fmt.Sprintf("first-%d", i))); err != nil {
			t.Fatalf("append: %v", err)
		}
	}
	before := p.Spares()
	if len(before) == 0 {
		t.Fatal("expected ready spares")
	}
	spareInfo, err := os.Stat(before[0].Path)
	if err != nil {
		t.Fatalf("stat spare: %v", err)
	}
	res, err := p.Rollover()
	if err != nil {
		t.Fatalf("Rollover: %v", err)
	}
	if !res.UsedPrewarmed || res.SynchronousFallback {
		t.Fatalf("rollover did not use a prewarmed spare: %+v", res)
	}
	after, err := os.Stat(res.SegmentPath)
	if err != nil {
		t.Fatalf("stat rolled segment: %v", err)
	}
	if !os.SameFile(spareInfo, after) {
		t.Fatal("rollover created a new inode instead of renaming the prewarmed spare")
	}
	for i := 0; i < 10; i++ {
		if _, err := p.Append([]byte(fmt.Sprintf("second-%d", i))); err != nil {
			t.Fatalf("append after rollover: %v", err)
		}
	}
	if got := len(collectReplay(t, p)); got != 20 {
		t.Fatalf("replay count = %d, want 20", got)
	}
	st := p.Stats()
	if st.Rollovers != 1 || st.PrewarmedRollovers != 1 || st.SyncFallbacks != 0 {
		t.Fatalf("unexpected stats: %+v", st)
	}
	if err := p.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	p2, report2 := openTestPool(t, cfg)
	if report2.Quarantined != 0 || report2.BlankRemoved != 0 {
		t.Fatalf("clean restart performed destructive recovery: %+v", report2)
	}
	if got := len(collectReplay(t, p2)); got != 20 {
		t.Fatalf("replay after restart = %d, want 20", got)
	}
	if st := p2.Stats(); st.Segments != 2 || st.ActiveSegment != 2 {
		t.Fatalf("restart stats: %+v", st)
	}
	waitReady(t, p2, cfg.PoolTarget)
}

func TestValidEmptyTailIsKept(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if st := p.Stats(); st.Segments != 1 || st.ActiveSegment != 1 {
		t.Fatalf("initial stats: %+v", st)
	}
	if err := p.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	p2, report := openTestPool(t, cfg)
	if report.BlankRemoved != 0 || report.Quarantined != 0 {
		t.Fatalf("valid empty tail was cleaned: %+v", report)
	}
	if st := p2.Stats(); st.Segments != 1 || st.ActiveSegment != 1 {
		t.Fatalf("reopened empty tail stats: %+v", st)
	}
	if _, err := p2.Append([]byte("after-empty-tail")); err != nil {
		t.Fatalf("append to empty tail: %v", err)
	}
	got := collectReplay(t, p2)
	if len(got) != 1 || string(got[0].Payload) != "after-empty-tail" {
		t.Fatalf("unexpected replay: %+v", got)
	}
}

func TestSynchronousFallbackStillCompletes(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	cfg.SpareWait = 2 * time.Millisecond
	p, _ := openTestPool(t, cfg)

	payload := bytes.Repeat([]byte("x"), 200)
	for i := 0; i < 80; i++ {
		if _, err := p.Append(payload); err != nil {
			t.Fatalf("append %d: %v", i, err)
		}
	}
	if got := len(collectReplay(t, p)); got != 80 {
		t.Fatalf("replay count = %d, want 80", got)
	}
	st := p.Stats()
	if st.SyncFallbacks == 0 {
		t.Fatalf("expected a synchronous fallback with empty pool, stats=%+v", st)
	}
}

func TestRecordTooLarge(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	tooBig := make([]byte, cfg.dataCapacity())
	if _, err := p.Append(tooBig); err != ErrRecordTooLarge {
		t.Fatalf("Append oversized error = %v, want ErrRecordTooLarge", err)
	}
}

func TestRequirePrewarmedReturnsNoSpare(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	cfg.RequirePrewarmed = true
	cfg.SpareWait = 5 * time.Millisecond
	p, _ := openTestPool(t, cfg)
	if _, err := p.Rollover(); err != ErrNoSpare {
		t.Fatalf("Rollover error = %v, want ErrNoSpare", err)
	}
}

func TestReadySparesSurviveRestart(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 4
	p, _ := openTestPool(t, cfg)
	waitReady(t, p, 4)
	before := p.Spares()
	if len(before) != 4 {
		t.Fatalf("spares before close = %d, want 4", len(before))
	}
	if err := p.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	p2, report := openTestPool(t, cfg)
	if report.SparesRenumbered != 0 || report.StaleSparesRemoved != 0 {
		t.Fatalf("unexpected spare recovery: %+v", report)
	}
	after := p2.Spares()
	if len(after) != len(before) {
		t.Fatalf("spares after restart = %d, want %d", len(after), len(before))
	}
	for i := range before {
		if before[i].Seq != after[i].Seq || before[i].Path != after[i].Path {
			t.Fatalf("spare %d changed across restart: before=%+v after=%+v", i, before[i], after[i])
		}
	}
}

func TestConcurrentAppendAndRollover(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.SegmentSize = 16 * 1024
	cfg.PoolTarget = 4
	cfg.SpareWait = 100 * time.Millisecond
	cfg.RefillInterval = time.Millisecond
	p, _ := openTestPool(t, cfg)
	waitReady(t, p, cfg.PoolTarget)

	const writers = 8
	const perWriter = 40
	errCh := make(chan error, writers+1)
	done := make(chan struct{})
	for w := 0; w < writers; w++ {
		go func(w int) {
			for i := 0; i < perWriter; i++ {
				payload := []byte(fmt.Sprintf("w%d-r%d", w, i))
				if _, err := p.Append(payload); err != nil {
					errCh <- err
					return
				}
			}
			errCh <- nil
		}(w)
	}
	go func() {
		defer close(done)
		ticker := time.NewTicker(time.Millisecond)
		defer ticker.Stop()
		for i := 0; i < 25; i++ {
			<-ticker.C
			if _, err := p.Rollover(); err != nil {
				errCh <- err
				return
			}
		}
		errCh <- nil
	}()

	for i := 0; i < writers+1; i++ {
		if err := <-errCh; err != nil {
			t.Fatalf("worker error: %v", err)
		}
	}
	<-done
	records := collectReplay(t, p)
	if len(records) != writers*perWriter {
		t.Fatalf("replay count = %d, want %d", len(records), writers*perWriter)
	}
	seen := make(map[string]bool, len(records))
	for _, r := range records {
		seen[string(r.Payload)] = true
	}
	if len(seen) != len(records) {
		t.Fatalf("duplicate records detected: unique=%d total=%d", len(seen), len(records))
	}
}

func TestConcurrentClose(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 2
	p, _ := openTestPool(t, cfg)
	waitReady(t, p, 2)
	errCh := make(chan error, 4)
	for i := 0; i < 4; i++ {
		go func(i int) {
			for j := 0; ; j++ {
				if _, err := p.Append([]byte(fmt.Sprintf("c%d-%d", i, j))); err != nil {
					errCh <- err
					return
				}
			}
		}(i)
	}
	time.Sleep(5 * time.Millisecond)
	if err := p.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	for i := 0; i < 4; i++ {
		if err := <-errCh; err != ErrClosed {
			t.Fatalf("concurrent append error = %v, want ErrClosed", err)
		}
	}
}

func TestPoolFilesStayOutOfSegmentNamespace(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	p, _ := openTestPool(t, cfg)
	waitReady(t, p, cfg.PoolTarget)

	segEntries, err := os.ReadDir(filepath.Join(dir, "segments"))
	if err != nil {
		t.Fatal(err)
	}
	for _, e := range segEntries {
		if _, ok := parseSegmentFileName(e.Name()); !ok {
			t.Fatalf("unexpected file in segment namespace: %s", e.Name())
		}
	}
	poolEntries, err := os.ReadDir(filepath.Join(dir, ".pool"))
	if err != nil {
		t.Fatal(err)
	}
	ready := 0
	for _, e := range poolEntries {
		_, _, state, ok := parsePoolFileName(e.Name())
		if !ok {
			t.Fatalf("unexpected pool file name: %s", e.Name())
		}
		if state == StateReady {
			ready++
		}
	}
	if ready != cfg.PoolTarget {
		t.Fatalf("ready pool files = %d, want %d", ready, cfg.PoolTarget)
	}
}

func TestRootLockIsExclusiveAndReleased(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	p, err := Open(cfg)
	if err != nil {
		t.Fatalf("first Open: %v", err)
	}
	if _, err := Open(cfg); err != ErrLocked {
		t.Fatalf("second Open error = %v, want ErrLocked", err)
	}
	if err := p.Close(); err != nil {
		t.Fatalf("close first: %v", err)
	}
	p2, err := Open(cfg)
	if err != nil {
		t.Fatalf("Open after release: %v", err)
	}
	if err := p2.Close(); err != nil {
		t.Fatalf("close second: %v", err)
	}
}

func TestAutomaticRolloverStaysOnPrewarmedPath(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 4
	cfg.SpareWait = 100 * time.Millisecond
	p, _ := openTestPool(t, cfg)
	waitReady(t, p, cfg.PoolTarget)

	payload := bytes.Repeat([]byte("z"), 300)
	for i := 0; i < 100; i++ {
		if _, err := p.Append(payload); err != nil {
			t.Fatalf("append %d: %v", i, err)
		}
	}
	st := p.Stats()
	if st.Rollovers < 2 {
		t.Fatalf("expected automatic rollovers, stats=%+v", st)
	}
	if st.PrewarmedRollovers != st.Rollovers || st.SyncFallbacks != 0 {
		t.Fatalf("automatic rollover left the prewarmed path: %+v", st)
	}
	if got := len(collectReplay(t, p)); got != 100 {
		t.Fatalf("replay count = %d, want 100", got)
	}
}
