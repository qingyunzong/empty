package segmentdir

import (
	"fmt"
	"path/filepath"
	"testing"
)

// BenchmarkSnapshot measures the read-heavy hot path: taking and releasing a
// snapshot that pins the active segments. Run with GOMAXPROCS=1 to measure
// single-core throughput.
func BenchmarkSnapshot(b *testing.B) {
	dir := filepath.Join(b.TempDir(), "seg")
	d, err := Open(dir, Config{SyncInterval: 0})
	if err != nil {
		b.Fatal(err)
	}
	defer d.Close()
	const n = 64
	for i := 0; i < n; i++ {
		key := []byte{byte(i)}
		if _, err := d.Register(NewSegment{
			File: fmt.Sprintf("s-%d", i), MinKey: key, MaxKey: key,
		}); err != nil {
			b.Fatal(err)
		}
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		snap, err := d.Snapshot()
		if err != nil {
			b.Fatal(err)
		}
		snap.Release()
	}
}

// BenchmarkLookup measures point lookups against the ordered active set.
func BenchmarkLookup(b *testing.B) {
	dir := filepath.Join(b.TempDir(), "seg")
	d, _ := Open(dir, Config{SyncInterval: 0})
	defer d.Close()
	const n = 256
	for i := 0; i < n; i++ {
		key := []byte{byte(i)}
		if _, err := d.Register(NewSegment{
			File: fmt.Sprintf("s-%d", i), MinKey: key, MaxKey: key,
		}); err != nil {
			b.Fatal(err)
		}
	}
	keys := make([][]byte, n)
	for i := range keys {
		keys[i] = []byte{byte(i)}
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, ok := d.Lookup(keys[i%n]); !ok {
			b.Fatal("lookup miss")
		}
	}
}

// BenchmarkActiveSegments measures copying the active set.
func BenchmarkActiveSegments(b *testing.B) {
	dir := filepath.Join(b.TempDir(), "seg")
	d, _ := Open(dir, Config{SyncInterval: 0})
	defer d.Close()
	const n = 64
	for i := 0; i < n; i++ {
		key := []byte{byte(i)}
		d.Register(NewSegment{File: fmt.Sprintf("s-%d", i), MinKey: key, MaxKey: key})
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := d.ActiveSegments(); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkCommit measures a serialized single-segment replacement commit,
// which is the heaviest hot-path operation (journal encode + write under the
// write lock). Background fsync keeps the syscall off the critical path.
func BenchmarkCommit(b *testing.B) {
	dir := filepath.Join(b.TempDir(), "seg")
	d, _ := Open(dir, Config{SyncInterval: 0})
	defer d.Close()
	key := []byte("k")
	first, _ := d.Register(NewSegment{File: "seg-0", MinKey: key, MaxKey: key})
	prev := first.ID
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		segs, err := d.Commit(
			[]NewSegment{{File: fmt.Sprintf("seg-%d", i+1), MinKey: key, MaxKey: key}},
			[]uint64{prev},
		)
		if err != nil {
			b.Fatal(err)
		}
		prev = segs[0].ID
	}
}

// BenchmarkMixedOps models an embedded engine workload on a single goroutine:
// mostly snapshots/lookups with occasional commits, matching the 750k ops/s
// single-core target.
func BenchmarkMixedOps(b *testing.B) {
	dir := filepath.Join(b.TempDir(), "seg")
	d, _ := Open(dir, Config{SyncInterval: 0})
	defer d.Close()
	const slots = 8
	for i := 0; i < slots; i++ {
		key := []byte{byte(i)}
		d.Register(NewSegment{File: fmt.Sprintf("init-%d", i), MinKey: key, MaxKey: key})
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		switch i % 10 {
		case 0, 1, 2:
			snap, err := d.Snapshot()
			if err != nil {
				b.Fatal(err)
			}
			snap.Release()
		case 3, 4, 5, 6:
			if _, ok := d.Lookup([]byte{byte(i % slots)}); !ok {
				b.Fatal("miss")
			}
		default:
			key := []byte{byte(i % slots)}
			old, _ := d.Lookup(key)
			if _, err := d.Commit(
				[]NewSegment{{File: fmt.Sprintf("c-%d", i), MinKey: key, MaxKey: key}},
				[]uint64{old.ID},
			); err != nil {
				b.Fatal(err)
			}
		}
	}
}

// BenchmarkSnapshotSmall measures snapshot cost for a typical small active
// set (a handful of segments), which is the common single-partition case.
func BenchmarkSnapshotSmall(b *testing.B) {
	dir := filepath.Join(b.TempDir(), "seg")
	d, _ := Open(dir, Config{SyncInterval: 0})
	defer d.Close()
	for i := 0; i < 4; i++ {
		key := []byte{byte(i)}
		d.Register(NewSegment{File: fmt.Sprintf("s-%d", i), MinKey: key, MaxKey: key})
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		snap, err := d.Snapshot()
		if err != nil {
			b.Fatal(err)
		}
		snap.Release()
	}
}

// BenchmarkReadMostly models a realistic read-heavy engine: 90% point
// lookups/snapshots, 10% commits.
func BenchmarkReadMostly(b *testing.B) {
	dir := filepath.Join(b.TempDir(), "seg")
	d, _ := Open(dir, Config{SyncInterval: 0})
	defer d.Close()
	const slots = 8
	for i := 0; i < slots; i++ {
		key := []byte{byte(i)}
		d.Register(NewSegment{File: fmt.Sprintf("init-%d", i), MinKey: key, MaxKey: key})
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		key := []byte{byte(i % slots)}
		switch i % 10 {
		case 0:
			snap, err := d.Snapshot()
			if err != nil {
				b.Fatal(err)
			}
			snap.Release()
		case 9:
			old, _ := d.Lookup(key)
			if _, err := d.Commit(
				[]NewSegment{{File: fmt.Sprintf("c-%d", i), MinKey: key, MaxKey: key}},
				[]uint64{old.ID},
			); err != nil {
				b.Fatal(err)
			}
		default:
			if _, ok := d.Lookup(key); !ok {
				b.Fatal("miss")
			}
		}
	}
}
