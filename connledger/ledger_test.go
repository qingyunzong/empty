package connledger

import (
	"errors"
	"fmt"
	"path/filepath"
	"testing"
)

func testDir(t testing.TB) string {
	t.Helper()
	dir := filepath.Join(t.TempDir(), "ledger")
	return dir
}

func openTest(t testing.TB, cfg Config) *Ledger {
	t.Helper()
	l, err := Open(testDir(t), cfg)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	t.Cleanup(func() { _ = l.Close() })
	return l
}

func TestAcquireReleaseAndCounting(t *testing.T) {
	l := openTest(t, Config{Sync: SyncNever})

	if err := l.Acquire("t1", "c1"); err != nil {
		t.Fatalf("acquire: %v", err)
	}
	if err := l.Acquire("t1", "c2"); err != nil {
		t.Fatalf("acquire: %v", err)
	}
	if got := l.Active("t1"); got != 2 {
		t.Fatalf("active = %d, want 2", got)
	}

	// Duplicate acquire must not double-count.
	if !errors.Is(l.Acquire("t1", "c1"), ErrConnExists) {
		t.Fatal("duplicate acquire should fail")
	}
	if got := l.Active("t1"); got != 2 {
		t.Fatalf("active after dup = %d, want 2", got)
	}

	// Repeated release is a no-op: the count can never go negative.
	if err := l.Release("t1", "c1"); err != nil {
		t.Fatalf("release: %v", err)
	}
	if err := l.Release("t1", "c1"); err != nil {
		t.Fatalf("double release: %v", err)
	}
	if err := l.Release("ghost", "c9"); err != nil {
		t.Fatalf("release unknown tenant: %v", err)
	}
	if got := l.Active("t1"); got != 1 {
		t.Fatalf("active after release = %d, want 1", got)
	}

	got := l.Connections("t1")
	if len(got) != 1 || got[0] != "c2" {
		t.Fatalf("connections = %v, want [c2]", got)
	}
}

func TestLimitNeverExceeded(t *testing.T) {
	l := openTest(t, Config{Sync: SyncNever})
	if err := l.SetLimit("t", 3); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 3; i++ {
		if err := l.Acquire("t", fmt.Sprintf("c%d", i)); err != nil {
			t.Fatalf("acquire %d: %v", i, err)
		}
	}
	if !errors.Is(l.Acquire("t", "overflow"), ErrLimitExceeded) {
		t.Fatal("expected ErrLimitExceeded")
	}
	if got := l.Active("t"); got != 3 {
		t.Fatalf("active = %d, want 3", got)
	}

	// After one release the slot opens again.
	if err := l.Release("t", "c0"); err != nil {
		t.Fatal(err)
	}
	if err := l.Acquire("t", "overflow"); err != nil {
		t.Fatalf("acquire after release: %v", err)
	}
	if got := l.Active("t"); got != 3 {
		t.Fatalf("active = %d, want 3", got)
	}

	limit, ok := l.Limit("t")
	if !ok || limit != 3 {
		t.Fatalf("limit = %d ok=%v, want 3 true", limit, ok)
	}
}

func TestKickAndEnforce(t *testing.T) {
	l := openTest(t, Config{Sync: SyncNever})
	for i := 0; i < 5; i++ {
		if err := l.Acquire("t", fmt.Sprintf("c%d", i)); err != nil {
			t.Fatal(err)
		}
	}

	if err := l.Kick("t", "c0"); err != nil {
		t.Fatal(err)
	}
	if err := l.Kick("t", "c0"); err != nil { // idempotent
		t.Fatal(err)
	}
	if got := l.Active("t"); got != 4 {
		t.Fatalf("after kick active = %d, want 4", got)
	}

	// Shrink the limit below current occupancy and enforce.
	if err := l.SetLimit("t", 2); err != nil {
		t.Fatal(err)
	}
	n, err := l.EnforceLimit("t")
	if err != nil {
		t.Fatal(err)
	}
	if n != 2 || l.Active("t") != 2 {
		t.Fatalf("enforced n=%d active=%d, want 2/2", n, l.Active("t"))
	}

	// KickTenant clears everything.
	n, err = l.KickTenant("t")
	if err != nil || n != 2 {
		t.Fatalf("kick tenant n=%d err=%v", n, err)
	}
	if l.Active("t") != 0 {
		t.Fatal("tenant should be empty")
	}
}
