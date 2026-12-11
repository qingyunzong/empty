package vstore

import (
	"strconv"
	"testing"
	"time"
)

func benchNames() (entities, nodes []string) {
	entities = make([]string, 1024)
	for i := range entities {
		entities[i] = "ent-" + strconv.Itoa(i)
	}
	nodes = make([]string, 4)
	for i := range nodes {
		nodes[i] = "n" + strconv.Itoa(i)
	}
	return
}

// BenchmarkMixedOps models the sync-engine workload: ~70% local advances,
// ~30% remote snapshot merges, spread over 1024 hot entities. Run with
// -cpu 1 to verify single-core throughput.
func BenchmarkMixedOps(b *testing.B) {
	s, err := Open(b.TempDir(), WithFlushInterval(50*time.Millisecond))
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()
	entities, nodes := benchNames()
	remote := ClockFromMap(map[string]uint64{"n1": 7, "n9": 3})
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if i%10 < 7 {
			if _, err := s.Advance(entities[i&1023], nodes[i%4]); err != nil {
				b.Fatal(err)
			}
		} else {
			if _, err := s.Merge(entities[i&1023], remote); err != nil {
				b.Fatal(err)
			}
		}
	}
}

func BenchmarkAdvance(b *testing.B) {
	s, err := Open(b.TempDir(), WithFlushInterval(50*time.Millisecond))
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()
	entities, _ := benchNames()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := s.Advance(entities[i&1023], "n1"); err != nil {
			b.Fatal(err)
		}
	}
}

func BenchmarkMerge(b *testing.B) {
	s, err := Open(b.TempDir(), WithFlushInterval(50*time.Millisecond))
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()
	entities, _ := benchNames()
	remote := ClockFromMap(map[string]uint64{"n1": 3, "n2": 9})
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, err := s.Merge(entities[i&1023], remote); err != nil {
			b.Fatal(err)
		}
	}
}
