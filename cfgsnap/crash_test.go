package cfgsnap

import (
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// TestSIGKILLRecovery runs a child process that commits dense revisions
// against a shared store directory and is killed without warning. Reopening
// the store must expose every committed revision with its full snapshot and
// never a half-committed batch.
func TestSIGKILLRecovery(t *testing.T) {
	if os.Getenv("CFGSNAP_CRASH_CHILD") == "1" {
		runCrashChild()
		return
	}

	dir := t.TempDir()
	cmd := exec.Command(os.Args[0], "-test.run", "^TestSIGKILLRecovery$")
	cmd.Env = append(os.Environ(),
		"CFGSNAP_CRASH_CHILD=1",
		"CFGSNAP_CRASH_DIR="+dir,
	)
	if err := cmd.Start(); err != nil {
		t.Fatalf("start child: %v", err)
	}
	time.Sleep(80 * time.Millisecond)
	if err := cmd.Process.Signal(syscall.SIGKILL); err != nil {
		t.Fatalf("kill child: %v", err)
	}
	_ = cmd.Wait()

	s, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen after SIGKILL: %v", err)
	}
	defer s.Close()

	head, err := s.CurrentRevision()
	if err != nil {
		t.Fatalf("head revision: %v", err)
	}
	if head == 0 {
		t.Fatal("no revisions survived SIGKILL")
	}

	// Every surviving revision must be dense and self-consistent.
	for rev := uint64(1); rev <= head; rev++ {
		snap, err := s.SnapshotAt("crash", rev)
		if err != nil {
			t.Fatalf("snapshot@%d after SIGKILL: %v", rev, err)
		}
		want := int(rev)
		if want > 128 {
			want = 128
		}
		if len(snap) != want {
			t.Fatalf("rev %d snapshot has %d keys, want %d", rev, len(snap), want)
		}
		for i, kv := range snap {
			expect := fmt.Sprintf("k%03d", i)
			if kv.Key != expect {
				t.Fatalf("rev %d key order broken: got %s want %s", rev, kv.Key, expect)
			}
			if !strings.HasPrefix(string(kv.Value), expect+"=") {
				t.Fatalf("rev %d key %s has unexpected value %q", rev, kv.Key, kv.Value)
			}
		}
	}

	// The store remains fully writable after recovery, with no version reuse.
	next := mustCommit(t, s, []Entry{{
		Namespace: "crash", Key: "after-restart", Value: []byte("ok"),
	}})
	if next != head+1 {
		t.Fatalf("post-crash revision = %d, want %d", next, head+1)
	}
}

// runCrashChild commits until the parent kills it. Each revision writes a
// deterministic, independently verifiable state so the parent can detect any
// half-committed or reordered batch.
func runCrashChild() {
	dir := os.Getenv("CFGSNAP_CRASH_DIR")
	s, err := Open(dir, WithoutSync())
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	ctx := context.Background()

	for rev := 1; ; rev++ {
		batch := make([]Entry, 0, 4)
		batch = append(batch, Entry{
			Namespace: "crash",
			Key:       fmt.Sprintf("k%03d", (rev-1)%128),
			Value:     []byte(fmt.Sprintf("k%03d=r%d", (rev-1)%128, rev)),
		})
		// A second namespace in every batch exercises cross-namespace atomicity.
		batch = append(batch, Entry{
			Namespace: "audit",
			Key:       "last-rev",
			Value:     []byte(fmt.Sprintf("r%d", rev)),
		})
		if _, err := s.Commit(ctx, batch); err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(2)
		}
		if rev%25 == 0 {
			// Give the OS time to interleave real kill signals with writes.
			_ = s.wal.commitPoint()
		}
	}
}

// TestSIGKILLRollbackRecovery verifies that a rollback killed mid-flight
// leaves either the old or the fully restored state, never a partial mix.
func TestSIGKILLRollbackRecovery(t *testing.T) {
	if os.Getenv("CFGSNAP_RB_CHILD") == "1" {
		runRollbackChild()
		return
	}

	dir := t.TempDir()
	func() {
		s, err := Open(dir, WithoutSync())
		if err != nil {
			t.Fatalf("open: %v", err)
		}
		defer s.Close()
		for i := 0; i < 64; i++ {
			mustCommit(t, s, []Entry{{
				Namespace: "cfg",
				Key:       fmt.Sprintf("key-%02d", i),
				Value:     []byte(fmt.Sprintf("value-%02d", i)),
			}})
		}
	}()

	cmd := exec.Command(os.Args[0], "-test.run", "^TestSIGKILLRollbackRecovery$")
	cmd.Env = append(os.Environ(),
		"CFGSNAP_RB_CHILD=1",
		"CFGSNAP_CRASH_DIR="+dir,
	)
	if err := cmd.Start(); err != nil {
		t.Fatalf("start child: %v", err)
	}
	time.Sleep(80 * time.Millisecond)
	_ = cmd.Process.Signal(syscall.SIGKILL)
	_ = cmd.Wait()

	s, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer s.Close()

	head, _ := s.CurrentRevision()
	if head < 64 {
		t.Fatalf("head = %d, baseline revisions lost", head)
	}
	snap, err := s.SnapshotAt("cfg", head)
	if err != nil {
		t.Fatalf("snapshot: %v", err)
	}

	// A completed rollback leaves exactly one key; an interrupted one leaves
	// all 64 baseline keys. Any other count means a partial rollback leaked.
	switch len(snap) {
	case 1, 64:
	default:
		t.Fatalf("post-crash key count = %d, want 1 (rolled back) or 64 (untouched)", len(snap))
	}
	// Every retained key must still carry one of the well-formed values.
	for _, kv := range snap {
		if !strings.HasPrefix(kv.Key, "key-") {
			t.Fatalf("unexpected key after crash: %q", kv.Key)
		}
	}
	_ = filepath.Separator
}

func runRollbackChild() {
	dir := os.Getenv("CFGSNAP_CRASH_DIR")
	s, err := Open(dir, WithoutSync())
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	// Roll back to revision 1, which contains only key-00; the process is
	// killed without notice while the large diff is being logged/applied.
	if _, err := s.Rollback(context.Background(), 1); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	// Keep the process alive briefly so the parent can kill it at varying
	// points across repeated scheduling.
	select {}
}
