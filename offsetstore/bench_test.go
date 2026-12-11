package offsetstore

import "testing"

// BenchmarkLoad measures lock-free read throughput.
func BenchmarkLoad(b *testing.B) {
	s := mustOpenB(b, b.TempDir())
	defer s.Close()
	for p := int32(0); p < 256; p++ {
		if err := s.Commit("g", "topic", p, 1); err != nil {
			b.Fatal(err)
		}
	}
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			s.Load("g", "topic", int32(i&255))
			i++
		}
	})
}

// BenchmarkCommitAsync measures the async append path (WAL write +
// in-memory apply), durable against process crash on return.
func BenchmarkCommitAsync(b *testing.B) {
	s := mustOpenB(b, b.TempDir())
	defer s.Close()
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			if err := s.CommitAsync("g", "topic", int32(i&1023), int64(i)); err != nil {
				b.Fatal(err)
			}
			i++
		}
	})
}

// BenchmarkCommit measures synchronous (fsync-before-return) commit
// throughput with group commit. Throughput scales with concurrency:
// every fsync batch carries all commits arrived since the previous fsync.
func BenchmarkCommit(b *testing.B) {
	s := mustOpenB(b, b.TempDir())
	defer s.Close()
	b.SetParallelism(64)
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			if err := s.Commit("g", "topic", int32(i&1023), int64(i)); err != nil {
				b.Fatal(err)
			}
			i++
		}
	})
}

// BenchmarkMixed models a coordinator workload: ~95% loads, 5% async commits.
func BenchmarkMixed(b *testing.B) {
	s := mustOpenB(b, b.TempDir())
	defer s.Close()
	for p := int32(0); p < 256; p++ {
		if err := s.Commit("g", "topic", p, 1); err != nil {
			b.Fatal(err)
		}
	}
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		i := 0
		for pb.Next() {
			if i%20 == 0 {
				if err := s.CommitAsync("g", "topic", int32(i&255), int64(i)); err != nil {
					b.Fatal(err)
				}
			} else {
				s.Load("g", "topic", int32(i&255))
			}
			i++
		}
	})
}

func mustOpenB(b *testing.B, dir string, opts ...Option) *Store {
	b.Helper()
	s, err := Open(dir, opts...)
	if err != nil {
		b.Fatalf("Open: %v", err)
	}
	return s
}
