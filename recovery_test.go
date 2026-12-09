package segmentpool

import (
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

func writeFileOfSize(t *testing.T, path string, size int64) {
	t.Helper()
	f, err := os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_RDWR, 0o600)
	if err != nil {
		t.Fatalf("create %s: %v", path, err)
	}
	if err := f.Truncate(size); err != nil {
		_ = f.Close()
		t.Fatalf("truncate %s: %v", path, err)
	}
	if err := f.Close(); err != nil {
		t.Fatalf("close %s: %v", path, err)
	}
}

func TestBlankSegmentIsNeverAnEmptyTail(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if _, err := p.Append([]byte("durable")); err != nil {
		t.Fatalf("append: %v", err)
	}
	if err := p.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	blankPath := filepath.Join(dir, "segments", segmentFileName(99))
	writeFileOfSize(t, blankPath, cfg.SegmentSize)

	p2, report := openTestPool(t, cfg)
	if report.BlankRemoved != 1 {
		t.Fatalf("BlankRemoved = %d, want 1; report=%+v", report.BlankRemoved, report)
	}
	if _, err := os.Stat(blankPath); !os.IsNotExist(err) {
		t.Fatalf("blank segment still exists: %v", err)
	}
	if st := p2.Stats(); st.Segments != 1 || st.ActiveSegment != 1 {
		t.Fatalf("blank hot spare was mistaken for a segment: %+v", st)
	}
	records := collectReplay(t, p2)
	if len(records) != 1 || string(records[0].Payload) != "durable" {
		t.Fatalf("replay after blank cleanup: %+v", records)
	}
	if _, err := p2.Append([]byte("after-cleanup")); err != nil {
		t.Fatalf("append after cleanup: %v", err)
	}
}

func TestStrandedPoolHeaderInSegmentsIsRemoved(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if err := p.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	path := filepath.Join(dir, "segments", segmentFileName(42))
	h := newHeader(42, 12345, headerKindStandby)
	if err := os.WriteFile(path, encodeHeader(h), 0o600); err != nil {
		t.Fatalf("write standby: %v", err)
	}

	p2, report := openTestPool(t, cfg)
	if report.StrandedSparesRemoved != 1 {
		t.Fatalf("StrandedSparesRemoved = %d, want 1; report=%+v", report.StrandedSparesRemoved, report)
	}
	if _, err := os.Stat(path); !os.IsNotExist(err) {
		t.Fatalf("stranded spare still exists: %v", err)
	}
	if st := p2.Stats(); st.ActiveSegment != 1 {
		t.Fatalf("stranded spare became active: %+v", st)
	}
}

func TestTornAndForeignSegmentsAreQuarantined(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if err := p.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	shortPath := filepath.Join(dir, "segments", segmentFileName(70))
	if err := os.WriteFile(shortPath, append(magicActive[:], 1, 2, 3), 0o600); err != nil {
		t.Fatal(err)
	}
	foreignPath := filepath.Join(dir, "segments", segmentFileName(71))
	garbage := make([]byte, HeaderSize)
	for i := range garbage {
		garbage[i] = byte(i)
	}
	if err := os.WriteFile(foreignPath, garbage, 0o600); err != nil {
		t.Fatal(err)
	}

	p2, report := openTestPool(t, cfg)
	if report.Quarantined != 2 {
		t.Fatalf("Quarantined = %d, want 2; report=%+v", report.Quarantined, report)
	}
	if _, err := os.Stat(shortPath); !os.IsNotExist(err) {
		t.Fatalf("short segment still in segments namespace")
	}
	if _, err := os.Stat(foreignPath); !os.IsNotExist(err) {
		t.Fatalf("foreign segment still in segments namespace")
	}
	if _, err := os.Stat(filepath.Join(dir, "quarantine")); err != nil {
		t.Fatalf("quarantine directory missing: %v", err)
	}
	if st := p2.Stats(); st.ActiveSegment != 1 {
		t.Fatalf("recovery did not continue with a fresh active segment: %+v", st)
	}
}

func TestWarmingAndBlankReadySparesAreCleaned(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if err := p.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	poolDir := filepath.Join(dir, ".pool")
	warmPath := filepath.Join(poolDir, poolFileName(10, "abc123", StateWarming))
	writeFileOfSize(t, warmPath, cfg.SegmentSize)
	blankReadyPath := filepath.Join(poolDir, poolFileName(11, "def456", StateReady))
	writeFileOfSize(t, blankReadyPath, cfg.SegmentSize)

	_, report := openTestPool(t, cfg)
	if report.WarmingRemoved != 1 || report.BlankRemoved != 1 {
		t.Fatalf("warming=%d blank=%d, want 1/1; report=%+v", report.WarmingRemoved, report.BlankRemoved, report)
	}
	if _, err := os.Stat(warmPath); !os.IsNotExist(err) {
		t.Fatalf("warming file survived")
	}
	if _, err := os.Stat(blankReadyPath); !os.IsNotExist(err) {
		t.Fatalf("blank ready file survived")
	}
}

func TestInterruptedRolloverWithRecordsIsPromoted(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 1
	p, _ := openTestPool(t, cfg)
	if _, err := p.Append([]byte("segment-one")); err != nil {
		t.Fatalf("append: %v", err)
	}
	waitReady(t, p, 1)
	spares := p.Spares()
	if len(spares) != 1 || spares[0].Seq != 2 {
		t.Fatalf("unexpected spares: %+v", spares)
	}
	readyPath := spares[0].Path
	if err := p.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}

	// Simulate a rollover that wrote records through an already-open
	// descriptor, but whose directory rename did not survive power loss.
	f, err := os.OpenFile(readyPath, os.O_RDWR, 0)
	if err != nil {
		t.Fatalf("open ready: %v", err)
	}
	frame := encodeFrame([]byte("written-before-power-loss"))
	if _, err := f.WriteAt(frame, HeaderSize); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	p2, report := openTestPool(t, cfg)
	if report.SparesPromoted != 1 {
		t.Fatalf("SparesPromoted = %d, want 1; report=%+v", report.SparesPromoted, report)
	}
	records := collectReplay(t, p2)
	if len(records) != 2 ||
		string(records[0].Payload) != "segment-one" ||
		string(records[1].Payload) != "written-before-power-loss" {
		t.Fatalf("records were not recovered: %+v", records)
	}
	if st := p2.Stats(); st.ActiveSegment != 2 {
		t.Fatalf("promoted segment was not reopened as active: %+v", st)
	}
	if _, err := p2.Append([]byte("after-recovery")); err != nil {
		t.Fatalf("append after recovery: %v", err)
	}
}

func TestInvalidTailIsTruncated(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if _, err := p.Append([]byte("good")); err != nil {
		t.Fatal(err)
	}
	if err := p.Close(); err != nil {
		t.Fatal(err)
	}

	segPath := filepath.Join(dir, "segments", segmentFileName(1))
	f, err := os.OpenFile(segPath, os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	garbage := []byte("not-a-valid-frame-tail")
	// A preallocated segment has a zero-filled tail. Write the damage
	// immediately after the valid frame, where the scanner will encounter it
	// before the untouched zero region.
	if _, err := f.WriteAt(garbage, HeaderSize+FrameOverhead+int64(len("good"))); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	p2, report := openTestPool(t, cfg)
	if report.TruncatedTails != 1 {
		t.Fatalf("TruncatedTails = %d, want 1; report=%+v", report.TruncatedTails, report)
	}
	records := collectReplay(t, p2)
	if len(records) != 1 || string(records[0].Payload) != "good" {
		t.Fatalf("unexpected replay: %+v", records)
	}
}

func TestMixedCorruptionNeverAbortsStartup(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if _, err := p.Append([]byte("keep-me")); err != nil {
		t.Fatal(err)
	}
	if err := p.Close(); err != nil {
		t.Fatal(err)
	}

	segDir := filepath.Join(dir, "segments")
	writeFileOfSize(t, filepath.Join(segDir, segmentFileName(80)), cfg.SegmentSize)
	h := newHeader(81, 1, headerKindStandby)
	if err := os.WriteFile(filepath.Join(segDir, segmentFileName(81)), encodeHeader(h), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(segDir, segmentFileName(82)), []byte("torn"), 0o600); err != nil {
		t.Fatal(err)
	}
	poolDir := filepath.Join(dir, ".pool")
	writeFileOfSize(t, filepath.Join(poolDir, poolFileName(82, "aaa", StateWarming)), cfg.SegmentSize)
	writeFileOfSize(t, filepath.Join(poolDir, poolFileName(83, "bbb", StateReady)), cfg.SegmentSize)

	p2, report := openTestPool(t, cfg)
	if report.BlankRemoved != 2 || report.StrandedSparesRemoved != 1 || report.WarmingRemoved != 1 || report.Quarantined != 1 {
		t.Fatalf("unexpected recovery report: %+v", report)
	}
	records := collectReplay(t, p2)
	if len(records) != 1 || string(records[0].Payload) != "keep-me" {
		t.Fatalf("valid data lost: %+v", records)
	}
	if _, err := p2.Append([]byte("still-alive")); err != nil {
		t.Fatalf("startup did not continue: %v", err)
	}
}

func TestSequenceGapSpareIsRenumbered(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if err := p.Close(); err != nil {
		t.Fatal(err)
	}
	poolDir := filepath.Join(dir, ".pool")
	// Build a valid but empty ready spare at sequence 7 while the log only
	// has an empty segment 1. Startup must close the gap by renumbering it.
	path := filepath.Join(poolDir, poolFileName(7, "gap000", StateReady))
	h := newHeader(7, 7, headerKindActive)
	f, err := os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_RDWR, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.Truncate(cfg.SegmentSize); err != nil {
		t.Fatal(err)
	}
	if _, err := f.WriteAt(encodeHeader(h), 0); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	p2, report := openTestPool(t, cfg)
	if report.SparesRenumbered != 1 {
		t.Fatalf("SparesRenumbered = %d, want 1; report=%+v", report.SparesRenumbered, report)
	}
	spares := p2.Spares()
	if len(spares) != 1 || spares[0].Seq != 2 {
		t.Fatalf("spare was not renumbered to sequence 2: %+v", spares)
	}
	if _, err := p2.Append([]byte("x")); err != nil {
		t.Fatal(err)
	}
	if _, err := p2.Rollover(); err != nil {
		t.Fatal(err)
	}
	if st := p2.Stats(); st.ActiveSegment != 2 {
		t.Fatalf("renumbered spare not used: %+v", st)
	}
}

func TestGapInSegmentsIsReportedButNotFatal(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if err := p.Close(); err != nil {
		t.Fatal(err)
	}
	// Create a valid empty segment 5, leaving 2..4 missing.
	path := filepath.Join(dir, "segments", segmentFileName(5))
	h := newHeader(5, 5, headerKindActive)
	f, err := os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_RDWR, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.Truncate(cfg.SegmentSize); err != nil {
		t.Fatal(err)
	}
	if _, err := f.WriteAt(encodeHeader(h), 0); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	p2, report := openTestPool(t, cfg)
	if len(report.MissingSegments) != 3 {
		t.Fatalf("MissingSegments = %v, want 3 entries", report.MissingSegments)
	}
	if st := p2.Stats(); st.ActiveSegment != 5 {
		t.Fatalf("segment 5 not adopted: %+v", st)
	}
	if _, err := p2.Append([]byte(fmt.Sprint("after-gap"))); err != nil {
		t.Fatalf("gap aborted startup: %v", err)
	}
}

func TestRecordBearingSpareFillsAnOvertakenSequenceGap(t *testing.T) {
	dir := t.TempDir()
	cfg := testConfig(dir)
	cfg.PoolTarget = 0
	p, _ := openTestPool(t, cfg)
	if err := p.Close(); err != nil {
		t.Fatal(err)
	}

	// A later segment 4 exists, while segments 2 and 3 are holes. Simulate a
	// rollover to 3 that retained its records in the pool because its rename
	// was not durable while segment 4's rename was.
	seg4 := filepath.Join(dir, "segments", segmentFileName(4))
	h4 := newHeader(4, 4, headerKindActive)
	f4, err := os.OpenFile(seg4, os.O_CREATE|os.O_EXCL|os.O_RDWR, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if err := f4.Truncate(cfg.SegmentSize); err != nil {
		t.Fatal(err)
	}
	if _, err := f4.WriteAt(encodeHeader(h4), 0); err != nil {
		t.Fatal(err)
	}
	if err := f4.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := f4.Close(); err != nil {
		t.Fatal(err)
	}

	readyPath := filepath.Join(dir, ".pool", poolFileName(3, "orphan3", StateReady))
	h3 := newHeader(3, 3, headerKindActive)
	f3, err := os.OpenFile(readyPath, os.O_CREATE|os.O_EXCL|os.O_RDWR, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if err := f3.Truncate(cfg.SegmentSize); err != nil {
		t.Fatal(err)
	}
	if _, err := f3.WriteAt(encodeHeader(h3), 0); err != nil {
		t.Fatal(err)
	}
	frame := encodeFrame([]byte("orphaned-rollover-data"))
	if _, err := f3.WriteAt(frame, HeaderSize); err != nil {
		t.Fatal(err)
	}
	if err := f3.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := f3.Close(); err != nil {
		t.Fatal(err)
	}

	p2, report := openTestPool(t, cfg)
	if report.SparesPromoted != 1 {
		t.Fatalf("SparesPromoted = %d, want 1; report=%+v", report.SparesPromoted, report)
	}
	if _, err := os.Stat(filepath.Join(dir, "segments", segmentFileName(3))); err != nil {
		t.Fatalf("record-bearing spare did not fill the gap: %v", err)
	}
	records := collectReplay(t, p2)
	if len(records) != 1 || string(records[0].Payload) != "orphaned-rollover-data" {
		t.Fatalf("orphaned rollover records were lost: %+v", records)
	}
	if st := p2.Stats(); st.Segments != 3 || st.ActiveSegment != 4 {
		t.Fatalf("unexpected restart layout: %+v", st)
	}
}
