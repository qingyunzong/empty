package snapref

import (
	"path/filepath"
	"sync/atomic"
	"testing"
)

// BenchmarkBump measures pure global-version advance on the buffered hot path.
func BenchmarkBump(b *testing.B) {
	m, err := Open(Options{
		Directory:     filepath.Join(b.TempDir(), "store"),
		FlushInterval: 0, // keep ticking; hot path never blocks on it
	})
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = m.Close() })
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := m.Bump(); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	if err := m.Sync(); err != nil {
		b.Fatal(err)
	}
}

// BenchmarkRegisterRelease measures view register + immediate release, the
// dominant view-reference operation.
func BenchmarkRegisterRelease(b *testing.B) {
	m, err := Open(Options{
		Directory:     filepath.Join(b.TempDir(), "store"),
		FlushInterval: 0,
	})
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = m.Close() })
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		v, err := m.Register()
		if err != nil {
			b.Fatal(err)
		}
		if err := v.Release(); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	if err := m.Sync(); err != nil {
		b.Fatal(err)
	}
}

// BenchmarkMixedSingleGoroutine is the headline single-core metric: each
// iteration performs one version advance, one register and one release.
func BenchmarkMixedSingleGoroutine(b *testing.B) {
	m, err := Open(Options{
		Directory:     filepath.Join(b.TempDir(), "store"),
		FlushInterval: 0,
	})
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = m.Close() })
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := m.Bump(); err != nil {
			b.Fatal(err)
		}
		v, err := m.Register()
		if err != nil {
			b.Fatal(err)
		}
		if err := v.Release(); err != nil {
			b.Fatal(err)
		}
	}
	b.StopTimer()
	if err := m.Sync(); err != nil {
		b.Fatal(err)
	}
}

// BenchmarkRegisterReleaseParallel measures lock-shard scalability across
// goroutines (not part of the single-core target).
func BenchmarkRegisterReleaseParallel(b *testing.B) {
	m, err := Open(Options{
		Directory:     filepath.Join(b.TempDir(), "store"),
		FlushInterval: 0,
	})
	if err != nil {
		b.Fatal(err)
	}
	b.Cleanup(func() { _ = m.Close() })
	var held atomic.Int64
	b.ReportAllocs()
	b.ResetTimer()
	b.RunParallel(func(pb *testing.PB) {
		for pb.Next() {
			v, err := m.Register()
			if err != nil {
				b.Fatal(err)
			}
			held.Add(1)
			if err := v.Release(); err != nil {
				b.Fatal(err)
			}
			held.Add(-1)
		}
	})
	b.StopTimer()
	if err := m.Sync(); err != nil {
		b.Fatal(err)
	}
}
