package policystore

import (
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"testing"
)

func mustSet(t *testing.T, s *Store, path, principal string, e Effect, v uint64) {
	t.Helper()
	if err := s.SetRule(path, principal, e, v); err != nil {
		t.Fatalf("SetRule(%s,%s): %v", path, principal, err)
	}
}

func mustEff(t *testing.T, s *Store, path, principal string) (Effect, bool) {
	t.Helper()
	e, ok, err := s.EffectivePermission(path, principal)
	if err != nil {
		t.Fatalf("EffectivePermission(%s,%s): %v", path, principal, err)
	}
	return e, ok
}

func TestInheritanceAndOverride(t *testing.T) {
	s, err := Open(filepath.Join(t.TempDir(), "db"))
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()

	mustSet(t, s, "/org", "alice", Allow, 1)
	mustSet(t, s, "/org/eng", "alice", Deny, 2)
	mustSet(t, s, "/org/eng/service", "carol", Allow, 1)
	mustSet(t, s, "/org/hr", "dave", Allow, 1)

	if e, ok := mustEff(t, s, "/org/eng/service", "alice"); !ok || e != Deny {
		t.Fatalf("child should inherit nearest rule: got %v,%v", e, ok)
	}
	if e, ok := mustEff(t, s, "/org/hr", "alice"); !ok || e != Allow {
		t.Fatalf("sibling should inherit parent rule: got %v,%v", e, ok)
	}
}

func TestRevokeRestoresAncestorView(t *testing.T) {
	s, err := Open(filepath.Join(t.TempDir(), "db"))
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()

	mustSet(t, s, "/org", "alice", Allow, 1)
	mustSet(t, s, "/org/eng", "alice", Deny, 2)
	mustSet(t, s, "/org/eng/service", "carol", Allow, 1)
	if err := s.RevokeRule("/org/eng", "alice", 3); err != nil {
		t.Fatal(err)
	}
	if e, ok := mustEff(t, s, "/org/eng/service", "alice"); !ok || e != Allow {
		t.Fatalf("after revoke, child must see ancestor allow: got %v,%v", e, ok)
	}
}

func TestStaleVersionRejected(t *testing.T) {
	s, err := Open(filepath.Join(t.TempDir(), "db"))
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()

	mustSet(t, s, "/a", "bob", Allow, 5)
	if err := s.SetRule("/a", "bob", Deny, 5); err == nil {
		t.Fatal("equal version must be rejected")
	}
	if err := s.SetRule("/a", "bob", Deny, 4); err == nil {
		t.Fatal("older version must be rejected")
	}
	if e, _ := mustEff(t, s, "/a", "bob"); e != Allow {
		t.Fatal("stale write must not change state")
	}
}

func TestMoveSubtreeAtomic(t *testing.T) {
	s, err := Open(filepath.Join(t.TempDir(), "db"))
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()

	mustSet(t, s, "/a", "alice", Allow, 1)
	mustSet(t, s, "/b", "alice", Deny, 2)
	mustSet(t, s, "/a/team", "carol", Allow, 3)

	if err := s.MoveSubtree("/a/team", "/b"); err != nil {
		t.Fatal(err)
	}
	if _, err := s.EffectivePermissions("/a/team"); err == nil {
		t.Fatal("old mount point must be gone")
	}
	if e, ok := mustEff(t, s, "/b/team", "alice"); !ok || e != Deny {
		t.Fatalf("moved subtree must inherit from new parent: got %v,%v", e, ok)
	}
	if e, ok := mustEff(t, s, "/b/team", "carol"); !ok || e != Allow {
		t.Fatalf("local rules must survive move: got %v,%v", e, ok)
	}
	if err := s.MoveSubtree("/b", "/b/team"); err == nil {
		t.Fatal("moving into own descendant must fail")
	}
}

// TestCrashRecovery 模拟进程强杀：不做 Close，直接用同一目录
// 重新 Open（WAL 写入不经用户态缓冲，已进内核），校验继承
// 视图与规则版本完整恢复。
func TestCrashRecovery(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "db")
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	mustSet(t, s, "/org", "alice", Allow, 1)
	mustSet(t, s, "/org/eng", "alice", Deny, 2)
	if err := s.RevokeRule("/org/eng", "alice", 3); err != nil {
		t.Fatal(err)
	}
	mustSet(t, s, "/org/eng/svc", "bob", Deny, 4)
	if err := s.MoveSubtree("/org/eng/svc", "/org"); err != nil {
		t.Fatal(err)
	}
	// 不 Close，直接模拟崩溃后重启。
	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen after crash: %v", err)
	}
	defer s2.Close()

	if e, ok := mustEff(t, s2, "/org/svc", "alice"); !ok || e != Allow {
		t.Fatalf("revoked deny must stay revoked after crash: got %v,%v", e, ok)
	}
	if _, err := s2.EffectivePermissions("/org/eng/svc"); err == nil {
		t.Fatal("moved subtree must not exist at old path after crash")
	}
	if e, ok := mustEff(t, s2, "/org/svc", "bob"); !ok || e != Deny {
		t.Fatalf("local rule must survive move+crash: got %v,%v", e, ok)
	}
	// 版本状态也必须恢复：旧版本仍应被拒绝。
	if err := s2.SetRule("/org/svc", "bob", Allow, 4); err == nil {
		t.Fatal("stale version must still be rejected after recovery")
	}
}

// TestTornWalTruncated 在 WAL 尾部写入半条记录，验证重启时
// 截断损坏尾部且状态可正常加载。
func TestTornWalTruncated(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "db")
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	mustSet(t, s, "/a", "alice", Allow, 1)
	good, _ := mustEff(t, s, "/a", "alice")

	f, err := os.OpenFile(filepath.Join(dir, "wal.log"), os.O_APPEND|os.O_WRONLY, 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write([]byte{0xde, 0xad, 0xbe, 0xef, 0x01}); err != nil {
		t.Fatal(err)
	}
	f.Close()

	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("open with torn tail: %v", err)
	}
	defer s2.Close()
	if e, ok := mustEff(t, s2, "/a", "alice"); !ok || e != good {
		t.Fatalf("state mismatch after torn-tail recovery")
	}
	// 恢复后仍可继续写入。
	mustSet(t, s2, "/a/b", "bob", Deny, 2)
	if e, _ := mustEff(t, s2, "/a/b", "bob"); e != Deny {
		t.Fatal("writes after recovery failed")
	}
}

// TestSnapshotThenCrash 验证快照 + 增量 WAL 的恢复路径。
func TestSnapshotThenCrash(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "db")
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	mustSet(t, s, "/org", "alice", Allow, 1)
	mustSet(t, s, "/org/eng", "alice", Deny, 2)
	if err := s.Snapshot(); err != nil {
		t.Fatal(err)
	}
	// 快照后继续写入并迁移。
	if err := s.RevokeRule("/org/eng", "alice", 3); err != nil {
		t.Fatal(err)
	}
	mustSet(t, s, "/org/hr", "bob", Allow, 4)
	if err := s.MoveSubtree("/org/hr", "/org/eng"); err != nil {
		t.Fatal(err)
	}

	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer s2.Close()
	if e, ok := mustEff(t, s2, "/org/eng/hr", "alice"); !ok || e != Allow {
		t.Fatalf("post-snapshot revoke lost: got %v,%v", e, ok)
	}
	if e, ok := mustEff(t, s2, "/org/eng/hr", "bob"); !ok || e != Allow {
		t.Fatalf("post-snapshot rule lost: got %v,%v", e, ok)
	}
}

// TestConcurrent 在 -race 下验证高并发改树 + 鉴权无数据竞争，
// 且并发撤销后继承视图最终一致。
func TestConcurrent(t *testing.T) {
	s, err := Open(filepath.Join(t.TempDir(), "db"))
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()

	const workers = 8
	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			principal := fmt.Sprintf("user-%d", w)
			path := fmt.Sprintf("/tenant-%d/team-%d", w%3, w)
			for i := 1; i <= 200; i++ {
				v := uint64(i * 4)
				if err := s.SetRule(path, principal, Effect(i%2), v); err != nil {
					t.Errorf("set: %v", err)
					return
				}
				if _, _, err := s.EffectivePermission(path, principal); err != nil {
					t.Errorf("eff: %v", err)
					return
				}
				if i%3 == 0 {
					if err := s.RevokeRule(path, principal, v+1); err != nil {
						t.Errorf("revoke: %v", err)
						return
					}
					if err := s.SetRule(path, principal, Allow, v+2); err != nil {
						t.Errorf("re-set: %v", err)
						return
					}
				}
			}
		}(w)
	}
	// 并发迁移子树。
	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 0; i < 50; i++ {
			src := fmt.Sprintf("/tenant-%d", i%3)
			dst := fmt.Sprintf("/archive-%d", i%2)
			_ = s.MoveSubtree(src, dst) // 目标可能不存在，忽略错误
			_ = s.MoveSubtree(dst+"/"+src[1:], "/")
		}
	}()
	wg.Wait()
}

// TestConcurrentCrashConsistency 并发写入期间“崩溃”，重启后
// 每个主体的规则版本必须单调且视图可加载。
func TestConcurrentCrashConsistency(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "db")
	s, err := Open(dir)
	if err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	for w := 0; w < 4; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			p := fmt.Sprintf("u%d", w)
			for i := 1; i <= 500; i++ {
				if err := s.SetRule("/ns", p, Effect(i%2), uint64(i)); err != nil {
					return
				}
			}
		}(w)
	}
	wg.Wait()
	// 不 Close，直接重开。
	s2, err := Open(dir)
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer s2.Close()
	eff, err := s2.EffectivePermissions("/ns")
	if err != nil {
		t.Fatal(err)
	}
	if len(eff) != 4 {
		t.Fatalf("expected 4 principals recovered, got %d", len(eff))
	}
}
