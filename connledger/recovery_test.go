package connledger

import (
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"testing"
)

func reopen(t testing.TB, dir string, cfg Config) *Ledger {
	t.Helper()
	l, err := Open(dir, cfg)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	t.Cleanup(func() { _ = l.Close() })
	return l
}

func TestRecoveryConservation(t *testing.T) {
	dir := testDir(t)
	cfg := Config{Sync: SyncEveryOp}

	l := reopen(t, dir, cfg)
	if err := l.SetLimit("a", 100); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 10; i++ {
		if err := l.Acquire("a", fmt.Sprintf("a%d", i)); err != nil {
			t.Fatal(err)
		}
	}
	for i := 0; i < 5; i++ {
		if err := l.Acquire("b", fmt.Sprintf("b%d", i)); err != nil {
			t.Fatal(err)
		}
	}
	_ = l.Release("a", "a0")
	_ = l.Release("a", "a1")
	_ = l.Kick("b", "b0")
	wantA := []string{"a2", "a3", "a4", "a5", "a6", "a7", "a8", "a9"}
	wantB := []string{"b1", "b2", "b3", "b4"}
	if err := l.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	l2 := reopen(t, dir, cfg)
	if got := l2.Connections("a"); !equal(got, wantA) {
		t.Fatalf("a = %v, want %v", got, wantA)
	}
	if got := l2.Connections("b"); !equal(got, wantB) {
		t.Fatalf("b = %v, want %v", got, wantB)
	}
	if l2.Active("a") != 8 || l2.Active("b") != 4 {
		t.Fatal("recovered counts mismatch")
	}
	if limit, _ := l2.Limit("a"); limit != 100 {
		t.Fatalf("limit lost: %d", limit)
	}

	// Limit still enforced after restart.
	for i := 0; i < 92; i++ {
		if err := l2.Acquire("a", fmt.Sprintf("x%d", i)); err != nil {
			t.Fatalf("fill: %v", err)
		}
	}
	if err := l2.Acquire("a", "overflow"); err != ErrLimitExceeded {
		t.Fatalf("limit not enforced after recovery: %v", err)
	}
}

func TestTornTailTruncated(t *testing.T) {
	dir := testDir(t)
	cfg := Config{Sync: SyncEveryOp}
	l := reopen(t, dir, cfg)
	for i := 0; i < 20; i++ {
		if err := l.Acquire("t", fmt.Sprintf("c%02d", i)); err != nil {
			t.Fatal(err)
		}
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	// Append a half-written frame (valid magic start, garbage body) directly.
	segs, err := listSegmentSeqs(dir, 0)
	if err != nil || len(segs) != 1 {
		t.Fatalf("segments: %v %v", segs, err)
	}
	segPath := filepath.Join(dir, segmentFile(0, segs[0]))
	info, _ := os.Stat(segPath)
	f, err := os.OpenFile(segPath, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	// 16-byte header: magic, fake crc, length=3 at [6:10], reserved; followed
	// by exactly 3 payload bytes. The crc is fake so the frame is rejected and
	// the whole tail is treated as a torn write.
	garbage := []byte{
		0x45, 0x4C, 0xFF, 0xFF, 0xFF, 0xFF, 0x03, 0, 0, 0, 0, 0, 0, 0, 0, 0,
		'h', 'e', 'l',
	}
	if _, err := f.Write(garbage); err != nil {
		t.Fatal(err)
	}
	_ = f.Close()

	// Reopen must not fail and must drop exactly the torn tail.
	l2 := reopen(t, dir, cfg)
	if got := l2.Active("t"); got != 20 {
		t.Fatalf("active after torn recovery = %d, want 20", got)
	}
	if err := l2.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := l2.Close(); err != nil {
		t.Fatal(err)
	}
	if info2, _ := os.Stat(segPath); info2.Size() != info.Size() {
		t.Fatalf("segment size %d, want truncated to %d", info2.Size(), info.Size())
	}

	// The ledger must still accept new writes at the clean boundary.
	l3 := reopen(t, dir, cfg)
	if err := l3.Acquire("t", "new"); err != nil {
		t.Fatalf("write after truncation: %v", err)
	}
	if l3.Active("t") != 21 {
		t.Fatalf("active = %d, want 21", l3.Active("t"))
	}
}

func TestCompactionAndRotation(t *testing.T) {
	dir := testDir(t)
	cfg := Config{
		Sync:         SyncNever,
		Shards:       4,
		SegmentBytes: 4096,
		CompactBytes: 8192,
	}
	l := reopen(t, dir, cfg)
	if err := l.SetLimit("t", 0); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 2000; i++ {
		conn := fmt.Sprintf("conn-%05d", i)
		if err := l.Acquire("t", conn); err != nil {
			t.Fatalf("acquire %d: %v", i, err)
		}
		if i%3 == 0 {
			if err := l.Release("t", conn); err != nil {
				t.Fatal(err)
			}
		}
	}
	want := l.Connections("t")

	// Wait for background compactions to quiesce, then reopen.
	if err := l.Sync(); err != nil {
		t.Fatal(err)
	}
	for _, sh := range l.shards {
		sh.compactWg.Wait()
	}
	compactionsBefore := l.Stats().Compactions
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	l2 := reopen(t, dir, cfg)
	if got := l2.Connections("t"); !equal(got, want) {
		t.Fatalf("post-compaction set mismatch: got %d want %d", len(got), len(want))
	}
	if compactionsBefore == 0 {
		t.Fatal("expected at least one compaction")
	}
	// Snapshot file exists for the tenant's shard.
	foundSnap := false
	for i := 0; i < cfg.Shards; i++ {
		if _, err := os.Stat(filepath.Join(dir, snapshotFile(i))); err == nil {
			foundSnap = true
		}
	}
	if !foundSnap {
		t.Fatal("snapshot file missing")
	}
}

func TestConcurrentConservation(t *testing.T) {
	l := openTest(t, Config{Sync: SyncNever, Shards: 16})
	const tenants = 16
	const perTenant = 1000
	const goroutines = 8
	for i := 0; i < tenants; i++ {
		// Each tenant receives perTenant connection IDs total, shared across
		// all goroutines; the limit must never be crossed.
		if err := l.SetLimit(fmt.Sprintf("t%d", i), perTenant); err != nil {
			t.Fatal(err)
		}
	}

	var wg sync.WaitGroup
	for g := 0; g < goroutines; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			// Partition the global ID space so each tenant receives exactly
			// perTenant distinct IDs across all goroutines.
			totalIDs := tenants * perTenant
			for id := g; id < totalIDs; id += goroutines {
				tenant := fmt.Sprintf("t%d", id%tenants)
				conn := fmt.Sprintf("c-%07d", id)
				if err := l.Acquire(tenant, conn); err != nil {
					t.Errorf("acquire: %v", err)
					return
				}
				if id%2 == 0 {
					if err := l.Release(tenant, conn); err != nil {
						t.Errorf("release: %v", err)
						return
					}
				}
			}
		}(g)
	}
	wg.Wait()

	stats := l.Stats()
	var total int
	for i := 0; i < tenants; i++ {
		tenant := fmt.Sprintf("t%d", i)
		active := l.Active(tenant)
		if active > perTenant {
			t.Fatalf("tenant %s broke limit: %d", tenant, active)
		}
		total += active
		// Explicit set-length invariant: counter derived strictly from set.
		if active != len(l.Connections(tenant)) {
			t.Fatalf("count/set drift for %s", tenant)
		}
	}
	if int(stats.Connections) != total {
		t.Fatalf("aggregated count %d != sum %d", stats.Connections, total)
	}

	// Restart and confirm the exact active set is conserved.
	dir := l.dir
	if err := l.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}
	l2 := reopen(t, dir, Config{Sync: SyncNever, Shards: 16})
	var total2 int
	for i := 0; i < tenants; i++ {
		tenant := fmt.Sprintf("t%d", i)
		total2 += l2.Active(tenant)
	}
	if total2 != total {
		t.Fatalf("post-restart total %d != pre-restart %d", total2, total)
	}
}

func TestDirectoryLockExclusive(t *testing.T) {
	dir := testDir(t)
	l := reopen(t, dir, Config{Sync: SyncNever})
	if _, err := Open(dir, Config{Sync: SyncNever}); err != ErrLocked {
		t.Fatalf("second open err = %v, want ErrLocked", err)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}
	l2 := reopen(t, dir, Config{Sync: SyncNever})
	_ = l2
}

func TestSnapshotRoundTrip(t *testing.T) {
	snap := snapshot{
		shardID: 7,
		tenants: []snapTenant{
			{name: "alpha", limit: 5, conns: []string{"c1", "c2"}},
			{name: "beta", limit: 0, conns: nil},
		},
	}
	raw := encodeSnapshot(snap)
	got, err := decodeSnapshot(raw)
	if err != nil {
		t.Fatal(err)
	}
	if got.shardID != 7 || len(got.tenants) != 2 {
		t.Fatalf("decoded = %+v", got)
	}
	if got.tenants[0].name != "alpha" || got.tenants[0].limit != 5 ||
		!equal(got.tenants[0].conns, []string{"c1", "c2"}) {
		t.Fatalf("tenant decode mismatch: %+v", got.tenants[0])
	}

	// Flip a body byte: checksum must reject it.
	raw[len(raw)-1] ^= 0xFF
	if _, err := decodeSnapshot(raw); err == nil {
		t.Fatal("expected checksum error")
	}
}

func TestClosedLedgerRejectsOps(t *testing.T) {
	dir := testDir(t)
	l := reopen(t, dir, Config{Sync: SyncNever})
	if err := l.Acquire("t", "c"); err != nil {
		t.Fatal(err)
	}
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}
	if err := l.Acquire("t", "c2"); err != ErrClosed {
		t.Fatalf("acquire after close = %v, want ErrClosed", err)
	}
	if err := l.Release("t", "c"); err != ErrClosed {
		t.Fatalf("release after close = %v, want ErrClosed", err)
	}
	if err := l.Sync(); err != ErrClosed {
		t.Fatalf("sync after close = %v, want ErrClosed", err)
	}
	// Reopening must work after a clean close.
	l2 := reopen(t, dir, Config{Sync: SyncNever})
	if l2.Active("t") != 1 {
		t.Fatal("state lost across clean close/reopen")
	}
}

func TestCorruptSnapshotFallsBackToWAL(t *testing.T) {
	dir := testDir(t)
	// Large compaction threshold keeps all history in the WAL; we then plant a
	// bogus snapshot to prove a corrupt snapshot is ignored rather than fatal.
	cfg := Config{Sync: SyncEveryOp, Shards: 2, SegmentBytes: 1 << 20, CompactBytes: 1 << 30}
	l := reopen(t, dir, cfg)
	for i := 0; i < 300; i++ {
		if err := l.Acquire("t", fmt.Sprintf("c%d", i)); err != nil {
			t.Fatal(err)
		}
	}
	want := l.Connections("t")
	if err := l.Close(); err != nil {
		t.Fatal(err)
	}

	// Plant a corrupt snapshot for the tenant's shard. Recovery must ignore it
	// and rebuild purely from the WAL without error.
	sh := shardForTenant("t", cfg.Shards)
	p := filepath.Join(dir, snapshotFile(sh))
	if err := os.WriteFile(p, []byte("garbage-not-a-snapshot"), 0o600); err != nil {
		t.Fatal(err)
	}
	l2 := reopen(t, dir, cfg)
	if got := l2.Connections("t"); !equal(got, want) {
		t.Fatalf("wal fallback mismatch got %d want %d", len(got), len(want))
	}
}

func shardForTenant(tenant string, shards int) int {
	var h uint32 = 2166136261
	for i := 0; i < len(tenant); i++ {
		h ^= uint32(tenant[i])
		h *= 16777619
	}
	return int(h & uint32(shards-1))
}

func TestInvalidConfigRejected(t *testing.T) {
	if _, err := Open(testDir(t), Config{Shards: 3}); err == nil {
		t.Fatal("non-power-of-two shards should be rejected")
	}
	if _, err := Open(testDir(t), Config{SegmentBytes: 4096, CompactBytes: 1024}); err == nil {
		t.Fatal("compact < segment should be rejected")
	}
}

func equal(a, b []string) bool {
	if len(a) != len(b) {
		return false
	}
	x := append([]string(nil), a...)
	y := append([]string(nil), b...)
	sort.Strings(x)
	sort.Strings(y)
	for i := range x {
		if x[i] != y[i] {
			return false
		}
	}
	return true
}
