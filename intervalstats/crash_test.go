package intervalstats

import (
	"bufio"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

// crashChildKeySpace and the deterministic delta pattern below are shared
// between the helper process and the verifying parent.
func crashChildKey(i int) string { return fmt.Sprintf("key%04d", i%100) }

// TestCrashKillRecovery starts a helper process that synchronously commits
// a deterministic add stream, kills it with SIGKILL mid-stream, corrupts
// the WAL tail further, then reopens the store and verifies that every
// surviving version's interval sums are exactly correct.
func TestCrashKillRecovery(t *testing.T) {
	if os.Getenv("ISTATS_CRASH_HELPER") == "1" {
		runCrashHelper()
		return
	}
	dir := t.TempDir()
	cmd := exec.Command(os.Args[0], "-test.run=^TestCrashKillRecovery$")
	cmd.Env = append(os.Environ(), "ISTATS_CRASH_HELPER=1", "ISTATS_DIR="+dir)
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	cmd.Stderr = os.Stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	// Wait until the helper has committed a decent number of versions.
	sc := bufio.NewScanner(stdout)
	ticks := 0
	for sc.Scan() && ticks < 4 {
		if sc.Text() == "TICK" {
			ticks++
		}
	}
	if err := cmd.Process.Kill(); err != nil {
		t.Fatal(err)
	}
	cmd.Wait()

	// Simulate additional tail damage: a partial record header and garbage.
	walPath := filepath.Join(dir, walName)
	f, err := os.OpenFile(walPath, os.O_WRONLY|os.O_APPEND, 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write([]byte{0xde, 0xad, 0xbe, 0xef, 0x00}); err != nil {
		t.Fatal(err)
	}
	f.Close()

	// Reopen: the torn tail must be truncated, not fatal.
	s, err := Open(dir, &Options{SyncWrites: true})
	if err != nil {
		t.Fatalf("Open after crash: %v", err)
	}
	defer s.Close()
	v := s.Version()
	if v == 0 {
		t.Fatal("no versions recovered")
	}
	t.Logf("recovered %d versions", v)

	// Replay the deterministic model and verify every version's total and
	// a sliding key interval. The helper used SyncWrites, so every record
	// up to v must be intact and exact.
	vals := make(map[string]int64, 100)
	for i := 1; i <= int(v); i++ {
		vals[crashChildKey(i)] += int64(i)
		var total int64
		for _, x := range vals {
			total += x
		}
		mustRangeSum(t, s, uint64(i), "", "", total)
		if i%97 == 0 {
			lo, hi := crashChildKey(i), crashChildKey(i+37)
			if hi < lo {
				lo, hi = hi, lo
			}
			var want int64
			for j := 0; j < 100; j++ {
				k := crashChildKey(j)
				if k >= lo && k < hi {
					want += vals[k]
				}
			}
			mustRangeSum(t, s, uint64(i), lo, hi, want)
		}
	}
	// The store must keep accepting writes after recovery.
	nv := mustAdd(t, s, "post-crash", 1)
	if nv != v+1 {
		t.Fatalf("post-crash version = %d, want %d", nv, v+1)
	}
}

func runCrashHelper() {
	dir := os.Getenv("ISTATS_DIR")
	s, err := Open(dir, &Options{SyncWrites: true})
	if err != nil {
		os.Exit(2)
	}
	for i := 1; ; i++ {
		if _, err := s.Add(crashChildKey(i), int64(i)); err != nil {
			os.Exit(3)
		}
		if i%50 == 0 {
			fmt.Println("TICK")
		}
	}
}

// TestTornTailVariants checks that various kinds of WAL tail damage are
// truncated cleanly on open while all intact records survive.
func TestTornTailVariants(t *testing.T) {
	build := func(t *testing.T) (dir string, total int64) {
		dir = t.TempDir()
		s, err := Open(dir, &Options{SyncWrites: true})
		if err != nil {
			t.Fatal(err)
		}
		for i := 1; i <= 200; i++ {
			mustAdd(t, s, fmt.Sprintf("k%03d", i%17), 3)
			total += 3
		}
		if err := s.Close(); err != nil {
			t.Fatal(err)
		}
		return dir, total
	}
	walSize := func(t *testing.T, dir string) int64 {
		fi, err := os.Stat(filepath.Join(dir, walName))
		if err != nil {
			t.Fatal(err)
		}
		return fi.Size()
	}
	verify := func(t *testing.T, dir string, total int64) {
		s, err := Open(dir, nil)
		if err != nil {
			t.Fatalf("Open: %v", err)
		}
		defer s.Close()
		if got := s.Version(); got != 200 {
			t.Fatalf("Version() = %d, want 200", got)
		}
		mustRangeSum(t, s, 200, "", "", total)
		mustRangeSum(t, s, 100, "", "", 300)
	}

	t.Run("garbage appended", func(t *testing.T) {
		dir, total := build(t)
		f, _ := os.OpenFile(filepath.Join(dir, walName), os.O_WRONLY|os.O_APPEND, 0)
		f.Write([]byte{1, 2, 3, 4, 5, 6, 7, 8, 9})
		f.Close()
		verify(t, dir, total)
	})
	t.Run("truncated mid record", func(t *testing.T) {
		dir, total := build(t)
		size := walSize(t, dir)
		os.Truncate(filepath.Join(dir, walName), size-3)
		_ = total
		// The torn final record is dropped: version 200 is lost, 199 survives.
		s, err := Open(dir, nil)
		if err != nil {
			t.Fatalf("Open: %v", err)
		}
		defer s.Close()
		if got := s.Version(); got != 199 {
			t.Fatalf("Version() = %d, want 199", got)
		}
		mustRangeSum(t, s, 199, "", "", 199*3)
	})
	t.Run("bad crc record", func(t *testing.T) {
		dir, _ := build(t)
		walPath := filepath.Join(dir, walName)
		size := walSize(t, dir)
		f, _ := os.OpenFile(walPath, os.O_WRONLY, 0)
		// Overwrite the last record's CRC with garbage. Keys are 4 bytes,
		// so each add record is 8 + 19 + 4 = 31 bytes.
		f.WriteAt([]byte{0xff, 0xff, 0xff, 0xff}, size-31+4)
		f.Close()
		s, err := Open(dir, nil)
		if err != nil {
			t.Fatalf("Open: %v", err)
		}
		defer s.Close()
		if got := s.Version(); got != 199 {
			t.Fatalf("Version() = %d, want 199 (corrupt record truncated)", got)
		}
		mustRangeSum(t, s, 199, "", "", 199*3)
	})
	t.Run("truncated header", func(t *testing.T) {
		dir, _ := build(t)
		os.Truncate(filepath.Join(dir, walName), 4)
		s, err := Open(dir, nil)
		if err != nil {
			t.Fatalf("Open: %v", err)
		}
		defer s.Close()
		if got := s.Version(); got != 0 {
			t.Fatalf("Version() = %d, want 0", got)
		}
	})
}

// TestCorruptSnapshot ensures a damaged snapshot is reported, not misread.
func TestCorruptSnapshot(t *testing.T) {
	dir := t.TempDir()
	s, err := Open(dir, nil)
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 50; i++ {
		mustAdd(t, s, fmt.Sprintf("k%d", i), 1)
	}
	if err := s.Compact(); err != nil {
		t.Fatal(err)
	}
	if err := s.Close(); err != nil {
		t.Fatal(err)
	}
	p := filepath.Join(dir, snapshotName)
	data, err := os.ReadFile(p)
	if err != nil {
		t.Fatal(err)
	}
	data[len(data)/2] ^= 0xff
	if err := os.WriteFile(p, data, 0o666); err != nil {
		t.Fatal(err)
	}
	if _, err := Open(dir, nil); !errors.Is(err, ErrCorrupt) {
		t.Fatalf("Open with corrupt snapshot: err = %v, want ErrCorrupt", err)
	}
}
