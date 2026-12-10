package mvcc

import (
	"fmt"
	"runtime"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func TestBasicOperations(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()

	if err := idx.Put("a", "1"); err != nil {
		t.Fatal(err)
	}
	if v, ok := idx.Get("a"); !ok || string(v) != "1" {
		t.Fatalf("Get(a) = %q, %v", v, ok)
	}
	if err := idx.Put([]byte("a"), []byte("2")); err != nil {
		t.Fatal(err)
	}
	if v, ok := idx.GetString("a"); !ok || v != "2" {
		t.Fatalf("GetString(a) = %q, %v", v, ok)
	}
	if idx.Len() != 1 {
		t.Fatalf("Len = %d, want 1", idx.Len())
	}
	if err := idx.Delete("a"); err != nil {
		t.Fatal(err)
	}
	if _, ok := idx.Get("a"); ok {
		t.Fatal("deleted key is still visible")
	}
	if idx.Len() != 0 {
		t.Fatalf("Len = %d, want 0", idx.Len())
	}
	if err := idx.Delete("missing"); err != nil {
		t.Fatal(err)
	}
}

func TestPutAndGetCopyValues(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()
	val := []byte("value")
	if err := idx.Put("k", val); err != nil {
		t.Fatal(err)
	}
	val[0] = 'X'
	if v, _ := idx.Get("k"); string(v) != "value" {
		t.Fatalf("stored value changed through caller slice: %q", v)
	}
	got, _ := idx.Get("k")
	got[0] = 'Y'
	if v, _ := idx.Get("k"); string(v) != "value" {
		t.Fatalf("stored value changed through returned slice: %q", v)
	}
}

func TestSnapshotIsolation(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()
	if err := idx.Put("k", "v0"); err != nil {
		t.Fatal(err)
	}
	snap := idx.Snapshot()
	if snap.Err() != nil {
		t.Fatal(snap.Err())
	}
	defer snap.Close()

	if err := idx.Put("k", "v1"); err != nil {
		t.Fatal(err)
	}
	if v, _ := idx.GetString("k"); v != "v1" {
		t.Fatalf("current = %q, want v1", v)
	}
	if v, _ := snap.GetString("k"); v != "v0" {
		t.Fatalf("snapshot = %q, want v0", v)
	}
	if err := idx.Delete("k"); err != nil {
		t.Fatal(err)
	}
	if v, ok := snap.GetString("k"); !ok || v != "v0" {
		t.Fatalf("snapshot after delete = %q, %v; want v0,true", v, ok)
	}
	if _, ok := idx.Get("k"); ok {
		t.Fatal("current value should be deleted")
	}
}

func TestSnapshotSeesPrefixConsistently(t *testing.T) {
	idx := New(WithGCInterval(0), WithShards(32))
	defer idx.Close()
	const keys = 8
	for i := 0; i < keys; i++ {
		if err := idx.Put(fmt.Sprintf("k%d", i), 0); err != nil {
			t.Fatal(err)
		}
	}
	snap := idx.Snapshot()
	defer snap.Close()
	done := make(chan struct{})
	go func() {
		defer close(done)
		for round := 1; round <= 1000; round++ {
			for i := 0; i < keys; i++ {
				_ = idx.Put(fmt.Sprintf("k%d", i), round)
			}
		}
	}()
	for {
		select {
		case <-done:
			for i := 0; i < keys; i++ {
				if v, ok := snap.GetString(fmt.Sprintf("k%d", i)); !ok || v != "0" {
					t.Fatalf("snapshot k%d = %q,%v", i, v, ok)
				}
			}
			return
		default:
			for i := 0; i < keys; i++ {
				if v, ok := snap.GetString(fmt.Sprintf("k%d", i)); !ok || v != "0" {
					t.Fatalf("snapshot k%d = %q,%v", i, v, ok)
				}
			}
			runtime.Gosched()
		}
	}
}

func TestLongSnapshotDoesNotPinEveryVersion(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()
	if err := idx.Put("k", 0); err != nil {
		t.Fatal(err)
	}
	snap := idx.Snapshot()
	const updates = 2000
	for i := 1; i <= updates; i++ {
		if err := idx.Put("k", i); err != nil {
			t.Fatal(err)
		}
	}
	if v, _ := snap.GetString("k"); v != "0" {
		t.Fatalf("snapshot = %q", v)
	}
	idx.Collect()
	stats := idx.Stats()
	// The snapshot needs version 0; the current head is version 2000.
	if stats.Versions > 2 {
		t.Fatalf("active long snapshot retained %d versions, want <= 2", stats.Versions)
	}
	if v, _ := snap.GetString("k"); v != "0" {
		t.Fatalf("snapshot after collect = %q", v)
	}
	if got, _ := idx.GetString("k"); got != "2000" {
		t.Fatalf("current after collect = %q", got)
	}
	if err := snap.Close(); err != nil {
		t.Fatal(err)
	}
	stats = idx.Stats()
	if stats.Versions != 1 {
		t.Fatalf("after snapshot close: %d versions, want 1", stats.Versions)
	}
}

func TestMultipleSnapshotsKeepOnlyNeededPivots(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()
	for i := 0; i <= 50; i++ {
		if err := idx.Put("k", i); err != nil {
			t.Fatal(err)
		}
	}
	s10 := idx.Snapshot()
	for i := 51; i <= 60; i++ {
		if err := idx.Put("k", i); err != nil {
			t.Fatal(err)
		}
	}
	s20 := idx.Snapshot()
	for i := 61; i <= 100; i++ {
		if err := idx.Put("k", i); err != nil {
			t.Fatal(err)
		}
	}
	if v, _ := s10.GetString("k"); v != "50" {
		t.Fatalf("s10 = %q", v)
	}
	if v, _ := s20.GetString("k"); v != "60" {
		t.Fatalf("s20 = %q", v)
	}
	idx.Collect()
	// Pivots for s10 (50), s20 (60), and head 100.
	if stats := idx.Stats(); stats.Versions > 3 {
		t.Fatalf("retained %d versions, want <= 3", stats.Versions)
	}
	if v, _ := s10.GetString("k"); v != "50" {
		t.Fatalf("s10 after collect = %q", v)
	}
	if v, _ := s20.GetString("k"); v != "60" {
		t.Fatalf("s20 after collect = %q", v)
	}
	s10.Close()
	s20.Close()
	idx.Collect()
	if stats := idx.Stats(); stats.Versions != 1 {
		t.Fatalf("retained %d versions after all snapshots closed", stats.Versions)
	}
}

func TestConcurrentReadersWritersAndCollector(t *testing.T) {
	idx := New(WithGCInterval(32), WithShards(16))
	defer idx.Close()
	if err := idx.Put("stable", "v0"); err != nil {
		t.Fatal(err)
	}
	snap := idx.Snapshot()

	var writers sync.WaitGroup
	stop := make(chan struct{})
	for g := 0; g < 4; g++ {
		writers.Add(1)
		go func(g int) {
			defer writers.Done()
			for i := 0; i < 20000; i++ {
				k := fmt.Sprintf("w%d-%d", g, i%128)
				_ = idx.Put(k, i)
				if i%7 == 0 {
					_ = idx.Delete(k)
				}
			}
		}(g)
	}
	writerDone := make(chan struct{})
	go func() { writers.Wait(); close(writerDone) }()
	var collector sync.WaitGroup
	collector.Add(1)
	go func() {
		defer collector.Done()
		for {
			idx.Collect()
			select {
			case <-stop:
				return
			case <-time.After(time.Millisecond):
			}
		}
	}()
	for {
		select {
		case <-writerDone:
			close(stop)
			collector.Wait()
			if v, ok := snap.GetString("stable"); !ok || v != "v0" {
				t.Fatalf("stable snapshot = %q,%v", v, ok)
			}
			if err := snap.Close(); err != nil {
				t.Fatal(err)
			}
			idx.Collect()
			if v, ok := idx.GetString("stable"); !ok || v != "v0" {
				t.Fatalf("stable current = %q,%v", v, ok)
			}
			return
		default:
			if v, ok := snap.GetString("stable"); !ok || v != "v0" {
				t.Fatalf("stable snapshot = %q,%v", v, ok)
			}
			runtime.Gosched()
		}
	}
}

func TestIteratorAndRange(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()
	for i := 0; i < 100; i++ {
		if err := idx.Put(fmt.Sprintf("k%03d", i), i); err != nil {
			t.Fatal(err)
		}
	}
	_ = idx.Put("deleted", "x")
	_ = idx.Delete("deleted")

	snap := idx.Snapshot()
	defer snap.Close()
	it := snap.NewIterator()
	count := 0
	for it.Next() {
		if it.KeyString() == "deleted" {
			t.Fatal("iterator returned a tombstoned key")
		}
		count++
	}
	if err := it.Err(); err != nil {
		t.Fatal(err)
	}
	if count != 100 {
		t.Fatalf("iterator count = %d, want 100", count)
	}
	if snap.Len() != 100 {
		t.Fatalf("snapshot len = %d, want 100", snap.Len())
	}

	keyCount := 0
	if err := snap.Range(func(k, v []byte) bool {
		keyCount++
		return true
	}); err != nil {
		t.Fatal(err)
	}
	if keyCount != 100 {
		t.Fatalf("range count = %d, want 100", keyCount)
	}
}

func TestFinalizerReleasesLostSnapshot(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()
	if err := idx.Put("k", 0); err != nil {
		t.Fatal(err)
	}
	func() {
		s := idx.Snapshot()
		for i := 1; i <= 500; i++ {
			_ = idx.Put("k", i)
		}
		idx.Collect()
		if s != nil {
			_ = s
		}
		// Intentionally do not Close: the finalizer is the recovery path.
	}()
	deadline := time.Now().Add(2 * time.Second)
	for idx.SnapshotCount() != 0 {
		if time.Now().After(deadline) {
			t.Fatalf("lost snapshot registration was not finalized; count=%d", idx.SnapshotCount())
		}
		runtime.GC()
		time.Sleep(time.Millisecond)
	}
	idx.Collect()
	if stats := idx.Stats(); stats.Versions != 1 {
		t.Fatalf("versions after finalizer = %d, want 1", stats.Versions)
	}
}

func TestConcurrentMixedAccess(t *testing.T) {
	idx := New(WithGCInterval(64), WithShards(64))
	defer idx.Close()
	var wg sync.WaitGroup
	var ops atomic.Int64
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := 0; i < 10000; i++ {
				k := fmt.Sprintf("key-%d", (g*7919+i)%1000)
				switch i % 5 {
				case 0, 1:
					_ = idx.Put(k, i)
				case 2, 3:
					_, _ = idx.Get(k)
				default:
					_ = idx.Delete(k)
				}
				ops.Add(1)
			}
		}(g)
	}
	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 0; i < 1000; i++ {
			_ = idx.Put("hot", i)
			s := idx.Snapshot()
			for j := 0; j < 10; j++ {
				_, _ = s.Get("hot")
			}
			_ = s.Close()
		}
	}()
	wg.Wait()
	if ops.Load() != 80000 {
		t.Fatalf("ops = %d", ops.Load())
	}
}

func TestValueTypes(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()
	cases := []struct {
		v    any
		want string
	}{
		{"s", "s"},
		{[]byte("b"), "b"},
		{42, "42"},
		{int64(-7), "-7"},
		{uint64(9), "9"},
		{nil, ""},
	}
	for i, c := range cases {
		k := fmt.Sprintf("k%d", i)
		if err := idx.Put(k, c.v); err != nil {
			t.Fatal(err)
		}
		if got, _ := idx.GetString(k); got != c.want {
			t.Fatalf("case %d = %q, want %q", i, got, c.want)
		}
	}
}

func TestSnapshotClosedReads(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()
	_ = idx.Put("k", "v")
	s := idx.Snapshot()
	_ = s.Close()
	if _, ok := s.Get("k"); ok {
		t.Fatal("closed snapshot returned a value")
	}
	if s.Err() == nil {
		t.Fatal("closed snapshot has no error")
	}
}

func TestRemoveAndDeleteIfExists(t *testing.T) {
	idx := New(WithGCInterval(0))
	defer idx.Close()
	_ = idx.Put("k", "v")
	if !idx.Remove("k") {
		t.Fatal("Remove reported a live key as absent")
	}
	if idx.Remove("k") {
		t.Fatal("Remove reported a deleted key as present")
	}
	if _, err := idx.DeleteIfExists("missing"); err != nil {
		t.Fatal(err)
	}
	_ = idx.Put("k2", "v")
	existed, err := idx.DeleteIfExists("k2")
	if err != nil || !existed {
		t.Fatalf("DeleteIfExists = %v,%v", existed, err)
	}
}

func TestSnapshotValueMatchesSequenceUnderGC(t *testing.T) {
	idx := New(WithGCInterval(1), WithShards(8))
	defer idx.Close()
	if err := idx.Put("hot", "v1"); err != nil {
		t.Fatal(err)
	}
	const writes = 20000
	var versionMu sync.RWMutex
	values := make([]string, writes+2)
	values[1] = "v1"

	done := make(chan struct{})
	go func() {
		defer close(done)
		for i := 2; i <= writes+1; i++ {
			versionMu.Lock()
			values[i] = fmt.Sprintf("v%d", i)
			versionMu.Unlock()
			if err := idx.Put("hot", values[i]); err != nil {
				t.Error(err)
				return
			}
		}
	}()
	stopGC := make(chan struct{})
	var gcDone sync.WaitGroup
	gcDone.Add(1)
	go func() {
		defer gcDone.Done()
		for {
			idx.Collect()
			select {
			case <-stopGC:
				return
			default:
				runtime.Gosched()
			}
		}
	}()
	for {
		select {
		case <-done:
			close(stopGC)
			gcDone.Wait()
			return
		default:
			s := idx.Snapshot()
			seq := s.Seq()
			if seq > 0 {
				versionMu.RLock()
				want := values[seq]
				versionMu.RUnlock()
				got, ok := s.GetString("hot")
				if !ok || got != want {
					t.Fatalf("seq %d: got %q,%v, want %q", seq, got, ok, want)
				}
			}
			_ = s.Close()
			runtime.Gosched()
		}
	}
}

func BenchmarkIndexGet(b *testing.B) {
	idx := New(WithGCInterval(0), WithShards(64))
	defer idx.Close()
	const n = 4096
	keys := make([][]byte, n)
	for i := 0; i < n; i++ {
		keys[i] = []byte(fmt.Sprintf("key-%08d", i))
		if err := idx.Put(keys[i], []byte("value")); err != nil {
			b.Fatal(err)
		}
	}
	b.ResetTimer()
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		_, _ = idx.Get(keys[i&(n-1)])
	}
}

func BenchmarkIndexPut(b *testing.B) {
	idx := New(WithGCInterval(0), WithShards(64))
	defer idx.Close()
	keys := make([][]byte, 4096)
	for i := range keys {
		keys[i] = []byte(fmt.Sprintf("key-%08d", i))
	}
	b.ResetTimer()
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		_ = idx.Put(keys[i&4095], []byte("value"))
	}
}

func BenchmarkSnapshotGet(b *testing.B) {
	idx := New(WithGCInterval(0), WithShards(64))
	defer idx.Close()
	const n = 4096
	keys := make([][]byte, n)
	for i := 0; i < n; i++ {
		keys[i] = []byte(fmt.Sprintf("key-%08d", i))
		if err := idx.Put(keys[i], []byte("value")); err != nil {
			b.Fatal(err)
		}
	}
	s := idx.Snapshot()
	defer s.Close()
	b.ResetTimer()
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		_, _ = s.Get(keys[i&(n-1)])
	}
}

func BenchmarkConcurrentMixed(b *testing.B) {
	idx := New(WithGCInterval(1024), WithShards(64))
	defer idx.Close()
	const n = 8192
	for i := 0; i < n; i++ {
		if err := idx.Put([]byte(fmt.Sprintf("key-%08d", i)), []byte("value")); err != nil {
			b.Fatal(err)
		}
	}
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			k := []byte(fmt.Sprintf("key-%08d", i&(n-1)))
			switch i % 10 {
			case 0:
				_ = idx.Put(k, []byte("value"))
			case 1:
				_ = idx.Delete(k)
			case 2:
				s := idx.Snapshot()
				_, _ = s.Get(k)
				_ = s.Close()
			default:
				_, _ = idx.Get(k)
			}
			i++
		}
	})
}

func BenchmarkConcurrentReadWrite(b *testing.B) {
	idx := New(WithGCInterval(4096), WithShards(64))
	defer idx.Close()
	const n = 8192
	for i := 0; i < n; i++ {
		if err := idx.Put([]byte(fmt.Sprintf("key-%08d", i)), []byte("value")); err != nil {
			b.Fatal(err)
		}
	}
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			k := []byte(fmt.Sprintf("key-%08d", i&(n-1)))
			if i%5 == 0 {
				_ = idx.Put(k, []byte("value"))
			} else {
				_, _ = idx.Get(k)
			}
			i++
		}
	})
}

func BenchmarkConcurrentSnapshotRead(b *testing.B) {
	idx := New(WithGCInterval(4096), WithShards(64))
	defer idx.Close()
	const n = 8192
	for i := 0; i < n; i++ {
		if err := idx.Put([]byte(fmt.Sprintf("key-%08d", i)), []byte("value")); err != nil {
			b.Fatal(err)
		}
	}
	snap := idx.Snapshot()
	defer snap.Close()
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			_, _ = snap.Get([]byte(fmt.Sprintf("key-%08d", i&(n-1))))
			i++
		}
	})
}

func BenchmarkPersistentPutNoFsync(b *testing.B) {
	dir := b.TempDir()
	idx, err := Open(dir, WithGCInterval(0), WithCheckpointOnClose(false))
	if err != nil {
		b.Fatal(err)
	}
	defer idx.Close()
	keys := make([][]byte, 4096)
	for i := range keys {
		keys[i] = []byte(fmt.Sprintf("key-%08d", i))
	}
	b.ResetTimer()
	b.ReportAllocs()
	for i := 0; i < b.N; i++ {
		_ = idx.Put(keys[i&4095], []byte("value"))
	}
}
