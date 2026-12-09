package segmentpool

import (
	"math/rand"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestRandomizedArtifactRecoveryNeverAborts(t *testing.T) {
	rng := rand.New(rand.NewSource(20261209))
	for iter := 0; iter < 40; iter++ {
		dir := t.TempDir()
		cfg := testConfig(dir)
		cfg.PoolTarget = 2
		cfg.SpareWait = 5 * time.Millisecond

		segDir := filepath.Join(dir, "segments")
		poolDir := filepath.Join(dir, ".pool")
		if err := os.MkdirAll(segDir, 0o700); err != nil {
			t.Fatal(err)
		}
		if err := os.MkdirAll(poolDir, 0o700); err != nil {
			t.Fatal(err)
		}

		var artifacts []string
		for n := 0; n < 6; n++ {
			seq := uint64(rng.Intn(12) + 1)
			kind := rng.Intn(7)
			var path string
			switch kind {
			case 0:
				path = filepath.Join(segDir, segmentFileName(seq))
				artifacts = append(artifacts, path)
				if err := os.WriteFile(path, nil, 0o600); err != nil {
					t.Fatal(err)
				}
			case 1:
				path = filepath.Join(segDir, segmentFileName(seq))
				artifacts = append(artifacts, path)
				_ = os.Remove(path)
				writeFileOfSize(t, path, cfg.SegmentSize)
			case 2:
				path = filepath.Join(segDir, segmentFileName(seq))
				artifacts = append(artifacts, path)
				raw := make([]byte, rng.Intn(5000)+1)
				_, _ = rng.Read(raw)
				if err := os.WriteFile(path, raw, 0o600); err != nil {
					t.Fatal(err)
				}
			case 3:
				path = filepath.Join(segDir, segmentFileName(seq))
				artifacts = append(artifacts, path)
				h := newHeader(seq, 99, headerKindStandby)
				if err := os.WriteFile(path, encodeHeader(h), 0o600); err != nil {
					t.Fatal(err)
				}
			case 4, 5:
				path = filepath.Join(segDir, segmentFileName(seq))
				artifacts = append(artifacts, path)
				_ = os.Remove(path)
				writeActiveFile(t, path, cfg.SegmentSize, seq, kind == 5)
			case 6:
				state := StateReady
				if rng.Intn(2) == 0 {
					state = StateWarming
				}
				path = filepath.Join(poolDir, poolFileName(seq, "rand", state))
				artifacts = append(artifacts, path)
				_ = os.Remove(path)
				if rng.Intn(2) == 0 {
					writeFileOfSize(t, path, cfg.SegmentSize)
				} else {
					writeActiveFile(t, path, cfg.SegmentSize, seq, rng.Intn(2) == 0)
				}
			}
		}

		p, report, err := OpenWithRecovery(cfg)
		if err != nil {
			t.Fatalf("iteration %d aborted startup: %v; actions=%+v artifacts=%v", iter, err, report.Actions, artifacts)
		}
		if _, err := p.Append([]byte("post-recovery-write")); err != nil {
			_ = p.Close()
			t.Fatalf("iteration %d is not writable: %v; actions=%+v", iter, err, report.Actions)
		}
		if err := p.Replay(func(Record) error { return nil }); err != nil {
			_ = p.Close()
			t.Fatalf("iteration %d replay: %v", iter, err)
		}
		if err := p.Close(); err != nil {
			t.Fatalf("iteration %d close: %v", iter, err)
		}
	}
}

func writeActiveFile(t *testing.T, path string, size int64, seq uint64, withRecord bool) {
	t.Helper()
	f, err := os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_RDWR, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.Truncate(size); err != nil {
		_ = f.Close()
		t.Fatal(err)
	}
	h := newHeader(seq, seq+1000, headerKindActive)
	if _, err := f.WriteAt(encodeHeader(h), 0); err != nil {
		_ = f.Close()
		t.Fatal(err)
	}
	if withRecord {
		frame := encodeFrame([]byte("random-artifact-record"))
		if _, err := f.WriteAt(frame, HeaderSize); err != nil {
			_ = f.Close()
			t.Fatal(err)
		}
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
}
