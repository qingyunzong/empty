package deletion

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

type failOnceHook struct {
	point string
	done  bool
}

func (f *failOnceHook) hook(point string, _ uint64) error {
	if point == f.point && !f.done {
		f.done = true
		return fmt.Errorf("injected %s failure", point)
	}
	return nil
}

func TestCheckpointFaultsAreAtomic(t *testing.T) {
	cases := []string{FaultSnapshotWrite, FaultSnapshotSync, FaultSnapshotRename}
	for _, fault := range cases {
		t.Run(fault, func(t *testing.T) {
			dir := t.TempDir()
			s, err := Open(dir, nil)
			if err != nil {
				t.Fatal(err)
			}
			const block = "b"
			for i := uint32(0); i < 50; i++ {
				if _, err := s.Delete(block, i); err != nil {
					t.Fatal(err)
				}
			}
			s.opts.OnFault = (&failOnceHook{point: fault}).hook

			if _, err := s.Checkpoint(); err == nil {
				t.Fatal("expected injected checkpoint failure")
			}

			// Failed checkpoint: all deletes must remain recoverable from WAL.
			reopened := reopenStore(t, s)
			for row := uint32(0); row < 50; row++ {
				if ok, _ := reopened.IsDeleted(block, row); !ok {
					t.Fatalf("row %d lost during failed checkpoint", row)
				}
			}

			if _, err := reopened.Checkpoint(); err != nil {
				t.Fatalf("retry checkpoint: %v", err)
			}
			again := reopenStore(t, reopened)
			for row := uint32(0); row < 50; row++ {
				if ok, _ := again.IsDeleted(block, row); !ok {
					t.Fatalf("row %d resurrected after checkpointed reopen", row)
				}
			}
			if n, _ := again.DeletedCount(block); n != 50 {
				t.Fatalf("count after checkpoint = %d", n)
			}
		})
	}
}

func TestCheckpointWALCompactionAndReplay(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.DeleteMany("b1", []uint32{1, 2, 3}); err != nil {
		t.Fatal(err)
	}
	if _, err := s.DeleteMany("b2", []uint32{10, 20}); err != nil {
		t.Fatal(err)
	}
	seq, err := s.Checkpoint()
	if err != nil {
		t.Fatal(err)
	}
	if seq != 2 {
		t.Fatalf("checkpoint seq = %d, want 2", seq)
	}

	walPath := filepath.Join(dir, DefaultWALName)
	data, err := os.ReadFile(walPath)
	if err != nil {
		t.Fatal(err)
	}
	// WAL should contain only the header plus the checkpoint marker frame.
	if len(data) != walHeaderLen+recHeader {
		t.Fatalf("WAL not compacted: %d bytes", len(data))
	}

	if _, err := s.Delete("b1", 99); err != nil {
		t.Fatal(err)
	}
	reopened, stats, err := openWithStats(t, dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	if !stats.SnapshotLoaded {
		t.Fatal("snapshot should be the replay baseline")
	}
	if stats.SnapshotSeq != 2 || stats.LastSeq != 3 || stats.RecordsReplayed != 1 {
		t.Fatalf("unexpected stats: %+v", stats)
	}
	for _, row := range []uint32{1, 2, 3, 99} {
		if ok, _ := reopened.IsDeleted("b1", row); !ok {
			t.Fatalf("b1 row %d missing after checkpoint replay", row)
		}
	}
	for _, row := range []uint32{10, 20} {
		if ok, _ := reopened.IsDeleted("b2", row); !ok {
			t.Fatalf("b2 row %d missing after checkpoint replay", row)
		}
	}
}

func TestCorruptSnapshotRejected(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Delete("b", 1); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Checkpoint(); err != nil {
		t.Fatal(err)
	}
	snapPath := filepath.Join(dir, DefaultSnapshotName)
	data, err := os.ReadFile(snapPath)
	if err != nil {
		t.Fatal(err)
	}
	data[len(data)-1] ^= 0xFF // break trailer CRC
	if err := os.WriteFile(snapPath, data, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	if _, err := Open(dir, nil); !errors.Is(err, errCorruptSnapshot) {
		t.Fatalf("expected corrupt snapshot error, got %v", err)
	}
}

func TestRepeatedCrashCycles(t *testing.T) {
	dir := t.TempDir()
	const block = "cyclic"

	committed := make(map[uint32]struct{})
	var nextRow uint32

	for cycle := 0; cycle < 8; cycle++ {
		s, err := Open(dir, nil)
		if err != nil {
			t.Fatalf("cycle %d open: %v", cycle, err)
		}
		for batch := 0; batch < 5; batch++ {
			rows := []uint32{nextRow, nextRow + 1, nextRow + 2}
			nextRow += 3
			if _, err := s.DeleteMany(block, rows); err != nil {
				t.Fatalf("cycle %d delete: %v", cycle, err)
			}
			for _, r := range rows {
				committed[r] = struct{}{}
			}
		}
		if cycle%2 == 0 {
			if _, err := s.Checkpoint(); err != nil {
				t.Fatalf("cycle %d checkpoint: %v", cycle, err)
			}
		}

		walPath := filepath.Join(dir, DefaultWALName)
		if err := s.Close(); err != nil {
			t.Fatal(err)
		}
		// Every odd cycle ends with a simulated power cut tearing the tail.
		if cycle%2 == 1 {
			info, err := os.Stat(walPath)
			if err != nil {
				t.Fatal(err)
			}
			_, good := walRows(t, walPath)
			if info.Size() > good {
				truncateWALAt(t, walPath, info.Size()-3)
			}
		}

		// Rows acknowledged before the crash must all survive reopen.
		verify, err := Open(dir, nil)
		if err != nil {
			t.Fatalf("cycle %d verify open: %v", cycle, err)
		}
		for row := range committed {
			if ok, _ := verify.IsDeleted(block, row); !ok {
				t.Fatalf("cycle %d: row %d resurrected", cycle, row)
			}
		}
		if err := verify.Close(); err != nil {
			t.Fatal(err)
		}
	}
}

func TestTornSnapshotTempIgnored(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Delete("b", 1); err != nil {
		t.Fatal(err)
	}
	// Simulate a crash between temp snapshot write and rename.
	tmp := filepath.Join(dir, DefaultSnapshotName+snapTempSuffix)
	if err := os.WriteFile(tmp, []byte("partial"), 0o600); err != nil {
		t.Fatal(err)
	}
	reopened := reopenStore(t, s)
	if ok, _ := reopened.IsDeleted("b", 1); !ok {
		t.Fatal("delete lost while stale temp snapshot existed")
	}
	if _, err := os.Stat(tmp); !os.IsNotExist(err) {
		t.Fatalf("stale temp snapshot not removed: %v", err)
	}
}
