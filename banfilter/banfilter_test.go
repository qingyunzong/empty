package banfilter

import (
	"path/filepath"
	"testing"
	"time"
)

type fakeClock struct{ t time.Time }

func (c *fakeClock) now() time.Time          { return c.t }
func (c *fakeClock) advance(d time.Duration) { c.t = c.t.Add(d) }

func testOpts(c *fakeClock) []Option {
	return []Option{
		WithClock(c.now),
		withoutFSync(),
		WithSyncInterval(time.Millisecond),
	}
}

func newTestFilter(t *testing.T, c *fakeClock) (*Filter, string) {
	t.Helper()
	dir := filepath.Join(t.TempDir(), "store")
	f, err := Open(dir, testOpts(c)...)
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	return f, dir
}

func reopen(t *testing.T, dir string, c *fakeClock) *Filter {
	t.Helper()
	f, err := Open(dir, testOpts(c)...)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	return f
}

func TestBanIsBannedUnban(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	f, _ := newTestFilter(t, clk)
	defer f.Close()

	if f.IsBanned("k1") {
		t.Fatal("empty filter should not ban anything")
	}
	if err := f.Ban("k1", time.Minute); err != nil {
		t.Fatal(err)
	}
	if err := f.BanUntil("perm", time.Time{}); err != nil {
		t.Fatal(err)
	}
	if !f.IsBanned("k1") || !f.IsBanned("perm") {
		t.Fatal("banned keys must match")
	}
	if f.Len() != 2 {
		t.Fatalf("Len = %d, want 2", f.Len())
	}

	if err := f.Unban("k1"); err != nil {
		t.Fatal(err)
	}
	if f.IsBanned("k1") {
		t.Fatal("unbanned key must not match")
	}
	if err := f.Unban("never-existed"); err != nil {
		t.Fatalf("unban missing key should be no-op, got %v", err)
	}
	if f.Len() != 1 {
		t.Fatalf("Len = %d, want 1", f.Len())
	}
}

func TestExpiryAndClean(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	f, _ := newTestFilter(t, clk)
	defer f.Close()

	if err := f.Ban("short", 10*time.Second); err != nil {
		t.Fatal(err)
	}
	if err := f.Ban("long", time.Hour); err != nil {
		t.Fatal(err)
	}

	clk.advance(20 * time.Second)
	if f.IsBanned("short") {
		t.Fatal("expired ban must not match")
	}
	if !f.IsBanned("long") {
		t.Fatal("unexpired ban must still match")
	}

	if err := f.Ban("gone", 5*time.Second); err != nil {
		t.Fatal(err)
	}
	clk.advance(10 * time.Second)
	// "short" was already lazily removed by the IsBanned call above, so
	// the batch sweep only reaps "gone".
	if n := f.CleanExpired(); n != 1 {
		t.Fatalf("CleanExpired removed %d, want 1", n)
	}
	if f.Len() != 1 || !f.IsBanned("long") {
		t.Fatal("only the long ban should remain")
	}
}

func TestWALReplay(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := filepath.Join(t.TempDir(), "store")

	f, err := Open(dir, testOpts(clk)...)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.Ban("a", time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := f.Ban("b", time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := f.Unban("a"); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}

	g := reopen(t, dir, clk)
	defer g.Close()
	if g.IsBanned("a") {
		t.Fatal("unbanned key must stay unbanned after replay")
	}
	if !g.IsBanned("b") {
		t.Fatal("active ban must survive replay")
	}
	if g.Len() != 1 {
		t.Fatalf("replayed Len = %d, want 1", g.Len())
	}
}

func TestUnbanDoesNotResurrectAcrossRestart(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	dir := filepath.Join(t.TempDir(), "store")

	f, err := Open(dir, testOpts(clk)...)
	if err != nil {
		t.Fatal(err)
	}
	if err := f.Ban("x", time.Hour); err != nil {
		t.Fatal(err)
	}
	if err := f.Unban("x"); err != nil {
		t.Fatal(err)
	}
	if err := f.Sync(); err != nil {
		t.Fatal(err)
	}
	// Hard-kill emulation: no Close, just drop the reference.
	f = nil

	g := reopen(t, dir, clk)
	defer g.Close()
	if g.IsBanned("x") {
		t.Fatal("tombstone must prevent resurrection")
	}
}
