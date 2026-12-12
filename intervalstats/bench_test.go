package intervalstats

import (
	"fmt"
	"testing"
)

// BenchmarkAdd measures pure add throughput. Run single-core with:
//
//	GOMAXPROCS=1 go test -bench . -benchtime=2s
func BenchmarkAdd(b *testing.B) {
	s, err := Open(b.TempDir(), nil)
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()
	keys := make([]string, 4096)
	for i := range keys {
		keys[i] = fmt.Sprintf("key%05d", i)
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := s.Add(keys[i&4095], 1); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkMixed measures a 90/10 add/range-sum workload, representative of
// the statistics-kernel use case.
func BenchmarkMixed(b *testing.B) {
	s, err := Open(b.TempDir(), nil)
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()
	keys := make([]string, 4096)
	for i := range keys {
		keys[i] = fmt.Sprintf("key%05d", i)
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if i%10 == 0 {
			lo := keys[(i*7)&4095]
			hi := keys[((i*7)+64)&4095]
			if hi < lo {
				lo, hi = hi, lo
			}
			if _, err := s.RangeSum(s.Version(), lo, hi); err != nil {
				b.Fatal(err)
			}
			continue
		}
		if _, err := s.Add(keys[i&4095], 1); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkRangeSum measures historical interval queries over 4096 keys.
func BenchmarkRangeSum(b *testing.B) {
	s, err := Open(b.TempDir(), nil)
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()
	var v uint64
	for i := 0; i < 4096; i++ {
		v, _ = s.Add(fmt.Sprintf("key%05d", i), int64(i))
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := s.RangeSum(v, "key01000", "key02000"); err != nil {
			b.Fatal(err)
		}
	}
}
