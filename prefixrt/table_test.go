package prefixrt

import (
	"net/netip"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

func newTestTable(t *testing.T, mode SyncMode) (*Table, string) {
	t.Helper()
	dir := t.TempDir()
	tbl, err := Open(dir, WithSyncMode(mode))
	if err != nil {
		t.Fatalf("open: %v", err)
	}
	return tbl, dir
}

func sampleRoutes() []Route {
	return []Route{
		{Prefix: MustParsePrefix("10.0.0.0/8"), NextHop: "nh-a", Metric: 10},
		{Prefix: MustParsePrefix("10.2.0.0/16"), NextHop: "nh-b", Metric: 20},
		{Prefix: MustParsePrefix("10.2.3.0/24"), NextHop: "nh-c", Metric: 30},
		{Prefix: MustParsePrefix("0.0.0.0/0"), NextHop: "nh-default"},
		{Prefix: MustParsePrefix("2001:db8::/32"), NextHop: "nh-v6"},
	}
}

func TestLookupLongestPrefix(t *testing.T) {
	tbl, _ := newTestTable(t, SyncAlways)
	defer tbl.Close()
	for _, r := range sampleRoutes() {
		if err := tbl.Upsert(r); err != nil {
			t.Fatalf("upsert: %v", err)
		}
	}
	cases := []struct {
		ip   string
		hop  string
		want bool
	}{
		{"10.2.3.4", "nh-c", true},
		{"10.2.9.9", "nh-b", true},
		{"10.9.9.9", "nh-a", true},
		{"8.8.8.8", "nh-default", true},
		{"2001:db8:1::1", "nh-v6", true},
		{"2001:db9::1", "", false},
	}
	for _, c := range cases {
		r, ok := tbl.Lookup(c.ip)
		if ok != c.want || (ok && r.NextHop != c.hop) {
			t.Fatalf("Lookup(%s)=(%v,%v) want hop=%s ok=%v", c.ip, r, ok, c.hop, c.want)
		}
	}
}

func TestPersistenceAndRecovery(t *testing.T) {
	dir := t.TempDir()
	tbl, err := Open(dir, WithSyncMode(SyncAlways))
	if err != nil {
		t.Fatal(err)
	}
	for _, r := range sampleRoutes() {
		if err := tbl.Upsert(r); err != nil {
			t.Fatal(err)
		}
	}
	if err := tbl.Close(); err != nil {
		t.Fatal(err)
	}

	tbl2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer tbl2.Close()
	if r, ok := tbl2.Lookup("10.2.3.4"); !ok || r.NextHop != "nh-c" {
		t.Fatalf("recovered LPM wrong: %v %v", r, ok)
	}
	if r, ok := tbl2.Lookup("8.8.8.8"); !ok || r.NextHop != "nh-default" {
		t.Fatalf("default route lost: %v %v", r, ok)
	}
	if r, ok := tbl2.Lookup("2001:db8::dead"); !ok || r.NextHop != "nh-v6" {
		t.Fatalf("v6 route lost: %v %v", r, ok)
	}
	n4, n6 := tbl2.Count()
	if n4 != 4 || n6 != 1 {
		t.Fatalf("counts after recovery = (%d,%d), want (4,1)", n4, n6)
	}
}

func TestBatchAtomicOnReplay(t *testing.T) {
	dir := t.TempDir()
	tbl, err := Open(dir, WithSyncMode(SyncAlways))
	if err != nil {
		t.Fatal(err)
	}
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("10.0.0.0/8"), NextHop: "old"})

	batch := []Op{
		Upsert(Route{Prefix: MustParsePrefix("10.1.0.0/16"), NextHop: "x"}),
		Upsert(Route{Prefix: MustParsePrefix("10.2.0.0/16"), NextHop: "y"}),
		Delete(MustParsePrefix("10.0.0.0/8")),
	}
	if err := tbl.Batch(batch); err != nil {
		t.Fatal(err)
	}
	if err := tbl.Close(); err != nil {
		t.Fatal(err)
	}

	re, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer re.Close()
	if _, ok := re.Get(MustParsePrefix("10.0.0.0/8")); ok {
		t.Fatal("delete not replayed")
	}
	if r, ok := re.Get(MustParsePrefix("10.1.0.0/16")); !ok || r.NextHop != "x" {
		t.Fatal("batch upsert 1 missing")
	}
	if _, ok := re.Get(MustParsePrefix("10.2.0.0/16")); !ok {
		t.Fatal("batch upsert 2 missing")
	}
}

func TestTornWALTailIsDiscarded(t *testing.T) {
	dir := t.TempDir()
	tbl, err := Open(dir, WithSyncMode(SyncAlways))
	if err != nil {
		t.Fatal(err)
	}
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("192.168.0.0/16"), NextHop: "committed"})
	if err := tbl.Flush(); err != nil {
		t.Fatal(err)
	}
	tbl.Close()

	walPath := filepath.Join(dir, walName)
	info, _ := os.Stat(walPath)
	original := info.Size()

	// Append garbage simulating a torn, never-committed record.
	f, err := os.OpenFile(walPath, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write([]byte{0x07, 0, 0, 0, 9, 1, 2, 3}); err != nil {
		t.Fatal(err)
	}
	f.Close()

	re, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen with torn tail: %v", err)
	}
	defer re.Close()
	if r, ok := re.Lookup("192.168.1.1"); !ok || r.NextHop != "committed" {
		t.Fatalf("committed data lost after torn tail: %v %v", r, ok)
	}
	repaired, _ := os.Stat(walPath)
	if repaired.Size() != original {
		t.Fatalf("WAL not repaired: %d != %d", repaired.Size(), original)
	}
}

func TestCorruptSnapshotFallsBack(t *testing.T) {
	dir := t.TempDir()
	tbl, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("172.16.0.0/12"), NextHop: "snap1"})
	if err := tbl.Snapshot(); err != nil {
		t.Fatal(err)
	}
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("172.17.0.0/16"), NextHop: "snap2"})
	if err := tbl.Snapshot(); err != nil {
		t.Fatal(err)
	}
	tbl.Close()

	main := filepath.Join(dir, snapName)
	backup := filepath.Join(dir, backupName)
	if _, err := os.Stat(backup); err != nil {
		t.Fatalf("backup snapshot missing: %v", err)
	}
	// Corrupt the newest index; recovery must fall back to the backup.
	if err := os.WriteFile(main, []byte("garbage-not-a-snapshot"), 0o600); err != nil {
		t.Fatal(err)
	}
	re, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen with corrupt index: %v", err)
	}
	defer re.Close()
	if r, ok := re.Lookup("172.16.5.5"); !ok || r.NextHop != "snap1" {
		t.Fatalf("backup fallback failed: %v %v", r, ok)
	}
}

func TestSwitchNextHop(t *testing.T) {
	tbl, _ := newTestTable(t, SyncAlways)
	defer tbl.Close()
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("10.0.0.0/8"), NextHop: "old"})
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("10.0.0.0/9"), NextHop: "old"})
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("11.0.0.0/8"), NextHop: "keep"})
	n, err := tbl.SwitchNextHop("old", "new")
	if err != nil || n != 2 {
		t.Fatalf("switch n=%d err=%v", n, err)
	}
	if r, _ := tbl.Lookup("10.0.0.1"); r.NextHop != "new" {
		t.Fatalf("switch not applied: %s", r.NextHop)
	}
	if r, _ := tbl.Lookup("11.0.0.1"); r.NextHop != "keep" {
		t.Fatal("unrelated route changed")
	}
}

func TestTTLExpiry(t *testing.T) {
	dir := t.TempDir()
	base := time.Unix(1_000_000, 0)
	clock := func() time.Time { return base }
	tbl, err := Open(dir, WithClock(clock))
	if err != nil {
		t.Fatal(err)
	}
	defer tbl.Close()
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("10.0.0.0/8"), NextHop: "ephemeral", TTL: time.Second})
	if _, ok := tbl.Lookup("10.1.1.1"); !ok {
		t.Fatal("route should be alive initially")
	}
	// Advance the injected clock beyond the TTL.
	tbl.now = func() time.Time { return base.Add(2 * time.Second) }
	if _, ok := tbl.Lookup("10.1.1.1"); ok {
		t.Fatal("expired route still returned")
	}
	if err := tbl.sweepExpired(); err != nil {
		t.Fatal(err)
	}
	if n4, _ := tbl.Count(); n4 != 0 {
		t.Fatalf("swept count=%d want 0", n4)
	}
}

func TestConcurrentNoRace(t *testing.T) {
	dir := t.TempDir()
	tbl, err := Open(dir, WithSyncMode(SyncDisabled))
	if err != nil {
		t.Fatal(err)
	}
	defer tbl.Close()

	var wg sync.WaitGroup
	stop := make(chan struct{})
	for g := 0; g < 6; g++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			i := 0
			for {
				select {
				case <-stop:
					return
				default:
				}
				p := MustParsePrefix("10.0.0.0/" + itoa((i%24)+1))
				_ = tbl.Upsert(Route{Prefix: p, NextHop: "nh"})
				_, _ = tbl.Lookup("10.0.0.1")
				i++
			}
		}(g)
	}
	time.Sleep(150 * time.Millisecond)
	close(stop)
	wg.Wait()
}

func TestSnapshotRoundTripEmpty(t *testing.T) {
	tbl, dir := newTestTable(t, SyncAlways)
	if err := tbl.Snapshot(); err != nil {
		t.Fatal(err)
	}
	tbl.Close()
	re, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer re.Close()
	if n4, n6 := re.Count(); n4 != 0 || n6 != 0 {
		t.Fatalf("empty snapshot counts=%d,%d", n4, n6)
	}
}

func TestNormalizeAddr(t *testing.T) {
	ip := netip.MustParseAddr("10.2.3.4")
	a, f, ok := normalizeIP(ip)
	if !ok || f != V4 || a[0] != 10 || a[3] != 4 {
		t.Fatalf("normalize v4 wrong: %x %v", a, f)
	}
}

func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	var b [4]byte
	i := len(b)
	for n > 0 {
		i--
		b[i] = byte('0' + n%10)
		n /= 10
	}
	return string(b[i:])
}

func TestSnapshotRotatesWAL(t *testing.T) {
	dir := t.TempDir()
	tbl, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("10.0.0.0/8"), NextHop: "a"})
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("11.0.0.0/8"), NextHop: "b"})
	if err := tbl.Snapshot(); err != nil {
		t.Fatal(err)
	}
	info, err := os.Stat(filepath.Join(dir, walName))
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() != 0 {
		t.Fatalf("WAL not rotated, size=%d", info.Size())
	}
	// Post-rotation writes replay on top of the snapshot correctly.
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("12.0.0.0/8"), NextHop: "c"})
	tbl.Close()

	re, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	defer re.Close()
	for _, tc := range []struct{ ip, hop string }{
		{"10.0.0.1", "a"}, {"11.0.0.1", "b"}, {"12.0.0.1", "c"},
	} {
		if r, ok := re.Lookup(tc.ip); !ok || r.NextHop != tc.hop {
			t.Fatalf("post-rotation recovery wrong for %s: %v", tc.ip, r)
		}
	}
}

func TestBatchVisibilityAtomic(t *testing.T) {
	dir := t.TempDir()
	tbl, err := Open(dir, WithSyncMode(SyncDisabled))
	if err != nil {
		t.Fatal(err)
	}
	defer tbl.Close()
	_ = tbl.Upsert(Route{Prefix: MustParsePrefix("10.0.0.0/8"), NextHop: "base"})

	const writers = 8
	var wg sync.WaitGroup
	for w := 0; w < writers; w++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < 200; i++ {
				ops := []Op{
					Upsert(Route{Prefix: MustParsePrefix("10.1.0.0/16"), NextHop: "x"}),
					Upsert(Route{Prefix: MustParsePrefix("10.2.0.0/16"), NextHop: "y"}),
					SwitchNextHop("x", "z"),
				}
				_ = tbl.Batch(ops)
				// A reader must always see a consistent trie and a valid LPM.
				if r, ok := tbl.Lookup("10.1.0.7"); !ok {
					t.Errorf("inconsistent read during batch")
					return
				} else if r.NextHop != "z" && r.NextHop != "base" && r.NextHop != "x" {
					t.Errorf("impossible next-hop %q", r.NextHop)
					return
				}
			}
		}(w)
	}
	wg.Wait()
}
