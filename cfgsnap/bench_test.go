package cfgsnap

import (
	"context"
	"fmt"
	"sync"
	"testing"
)

// BenchmarkReadGet measures point reads at the head revision. Reads take a
// short read lock, walk one immutable version chain and return a copied value.
func BenchmarkReadGet(b *testing.B) {
	dir := b.TempDir()
	s, err := Open(dir, WithoutSync())
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })

	ctx := context.Background()
	for i := 0; i < 64; i++ {
		if _, err := s.Commit(ctx, []Entry{{
			Namespace: "ns",
			Key:       fmt.Sprintf("k%d", i),
			Value:     []byte(fmt.Sprintf("value-%d", i)),
		}}); err != nil {
			b.Fatal(err)
		}
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, ok, err := s.Get("ns", fmt.Sprintf("k%d", i%64), 0); err != nil || !ok {
			b.Fatalf("get failed: ok=%v err=%v", ok, err)
		}
	}
}

// BenchmarkSnapshotRead measures full-namespace snapshot reads.
func BenchmarkSnapshotRead(b *testing.B) {
	dir := b.TempDir()
	s, err := Open(dir, WithoutSync())
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })

	batch := make([]Entry, 256)
	for i := range batch {
		batch[i] = Entry{
			Namespace: "ns",
			Key:       fmt.Sprintf("k%04d", i),
			Value:     []byte(fmt.Sprintf("value-%04d", i)),
		}
	}
	if _, err := s.Commit(context.Background(), batch); err != nil {
		b.Fatal(err)
	}

	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		snap, err := s.SnapshotAt("ns", 0)
		if err != nil || len(snap) != 256 {
			b.Fatalf("snapshot failed: len=%d err=%v", len(snap), err)
		}
	}
}

// BenchmarkWriteNoSync measures single-entry commits without fsync, isolating
// the WAL encoding + locking + MVCC publication cost.
func BenchmarkWriteNoSync(b *testing.B) {
	dir := b.TempDir()
	s, err := Open(dir, WithoutSync())
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })

	ctx := context.Background()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := s.Commit(ctx, []Entry{{
			Namespace: "ns",
			Key:       fmt.Sprintf("k%d", i%128),
			Value:     []byte("payload-value"),
		}}); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkWriteSync measures durable single-entry commits with fsync.
func BenchmarkWriteSync(b *testing.B) {
	dir := b.TempDir()
	s, err := Open(dir)
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })

	ctx := context.Background()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := s.Commit(ctx, []Entry{{
			Namespace: "ns",
			Key:       fmt.Sprintf("k%d", i%128),
			Value:     []byte("payload-value"),
		}}); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkWriteGroupSync measures durable single-entry commits with group
// commit: each revision is fsynced, but many revisions share each flush.
func BenchmarkWriteGroupSync(b *testing.B) {
	dir := b.TempDir()
	s, err := Open(dir, WithGroupCommit(0))
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })

	ctx := context.Background()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := s.Commit(ctx, []Entry{{
			Namespace: "ns",
			Key:       fmt.Sprintf("k%d", i%128),
			Value:     []byte("payload-value"),
		}}); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkWriteGroupSyncParallel measures durable write throughput when many
// goroutines share each fsync through the group commit window.
func BenchmarkWriteGroupSyncParallel(b *testing.B) {
	dir := b.TempDir()
	s, err := Open(dir, WithGroupCommit(0))
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })

	ctx := context.Background()
	b.ReportAllocs()
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			if _, err := s.Commit(ctx, []Entry{{
				Namespace: "ns",
				Key:       fmt.Sprintf("k%d", i%128),
				Value:     []byte("payload-value"),
			}}); err != nil {
				b.Fatal(err)
			}
			i++
		}
	})
}

// BenchmarkBatchCommitNoSync amortizes the per-commit cost over a 32-entry
// atomic batch, reporting throughput in individual entry operations.
func BenchmarkBatchCommitNoSync(b *testing.B) {
	dir := b.TempDir()
	s, err := Open(dir, WithoutSync())
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })

	ctx := context.Background()
	batch := make([]Entry, 32)
	for i := range batch {
		batch[i] = Entry{
			Namespace: "ns",
			Key:       fmt.Sprintf("k-%d", i),
			Value:     []byte("payload-value"),
		}
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := s.Commit(ctx, batch); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkMixed measures contended mixed traffic: writers serialize on the
// commit mutex while readers keep serving lock-light reads concurrently.
func BenchmarkMixed(b *testing.B) {
	dir := b.TempDir()
	s, err := Open(dir, WithoutSync())
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = s.Close() })

	ctx := context.Background()
	for i := 0; i < 32; i++ {
		if _, err := s.Commit(ctx, []Entry{{
			Namespace: "ns", Key: fmt.Sprintf("k%d", i), Value: []byte("v"),
		}}); err != nil {
			b.Fatal(err)
		}
	}

	b.ReportAllocs()
	b.ResetTimer()
	var wg sync.WaitGroup
	for i := 0; i < b.N; i++ {
		wg.Add(2)
		go func(i int) {
			defer wg.Done()
			_, _ = s.Commit(ctx, []Entry{{
				Namespace: "ns", Key: fmt.Sprintf("k%d", i%32), Value: []byte("x"),
			}})
		}(i)
		go func(i int) {
			defer wg.Done()
			_, _, _ = s.Get("ns", fmt.Sprintf("k%d", i%32), 0)
		}(i)
	}
	wg.Wait()
}
