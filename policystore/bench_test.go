package policystore

import (
	"fmt"
	"path/filepath"
	"runtime"
	"testing"
)

// BenchmarkMixedOps 单核混合负载：90% 有效权限查询 + 10% 规则
// 变更/撤销（含 WAL 落盘写）。目标 >= 700k ops/s。
func BenchmarkMixedOps(b *testing.B) {
	runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(runtime.NumCPU())
	s, err := Open(filepath.Join(b.TempDir(), "db"))
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()

	// 预建 4 层树与规则。
	for i := 0; i < 16; i++ {
		path := fmt.Sprintf("/t%d/team/svc/db", i)
		if err := s.SetRule(path, "alice", Allow, 1); err != nil {
			b.Fatal(err)
		}
		if err := s.SetRule(fmt.Sprintf("/t%d", i), "bob", Deny, 1); err != nil {
			b.Fatal(err)
		}
	}

	var version uint64 = 100
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		path := fmt.Sprintf("/t%d/team/svc/db", i%16)
		if i%10 == 0 {
			version++
			if err := s.SetRule(path, "carol", Effect(version%2), version); err != nil {
				b.Fatal(err)
			}
		} else {
			if _, _, err := s.EffectivePermission(path, "alice"); err != nil {
				b.Fatal(err)
			}
		}
	}
	b.StopTimer()
	b.ReportMetric(float64(b.Elapsed())/float64(b.N), "ns/op")
}

// BenchmarkEffectiveQuery 纯鉴权查询（读路径）。
func BenchmarkEffectiveQuery(b *testing.B) {
	runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(runtime.NumCPU())
	s, err := Open(filepath.Join(b.TempDir(), "db"))
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()
	if err := s.SetRule("/t/team/svc", "alice", Allow, 1); err != nil {
		b.Fatal(err)
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if _, _, err := s.EffectivePermission("/t/team/svc", "alice"); err != nil {
			b.Fatal(err)
		}
	}
}

// BenchmarkWrite 纯规则写入（含 WAL 追加）。
func BenchmarkWrite(b *testing.B) {
	runtime.GOMAXPROCS(1)
	defer runtime.GOMAXPROCS(runtime.NumCPU())
	s, err := Open(filepath.Join(b.TempDir(), "db"))
	if err != nil {
		b.Fatal(err)
	}
	defer s.Close()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if err := s.SetRule("/t/team/svc", "alice", Effect(i%2), uint64(i+1)); err != nil {
			b.Fatal(err)
		}
	}
}
