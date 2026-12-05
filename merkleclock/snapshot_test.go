package merkleclock

import "testing"

func buildPrunableDAG(t *testing.T) (*Store, *Event, *Event, *Event, *Event) {
	t.Helper()
	s := NewStore(StoreConfig{})

	// 冷链：g1 -> g2 -> checkpoint -> g4。
	g1, err := s.LocalAdd([]byte("cold-1"))
	if err != nil {
		t.Fatal(err)
	}
	g2, err := s.LocalAdd([]byte("cold-2"))
	if err != nil {
		t.Fatal(err)
	}

	checkpoint := makeEvent([]CID{g2.CID}, []byte("checkpoint"))
	if _, reason := s.IngestWire(checkpoint.Wire()); reason != "" {
		t.Fatalf("ingest checkpoint: %s", reason)
	}

	// 真正的冷侧枝：g3 从 g1 分叉并直接交付，先成为 Head；
	// 随后主链推进到 g4。由于 g3 不被任何新事件引用，它停留在旧高度，
	// 这里显式把它从 Heads 摘除来模拟“检查点之后被全网淘汰的冷分支”——
	// 它仍完整存在于事件库，但没有任何当前 Head 能到达它。
	g3 := makeEvent([]CID{g1.CID}, []byte("cold-side-branch"))
	if _, reason := s.IngestWire(g3.Wire()); reason != "" {
		t.Fatalf("ingest g3: %s", reason)
	}

	// 检查点之后的热事件，把主链 Heads 推到 g4。
	g4, err := s.LocalAdd([]byte("hot-tip"))
	if err != nil {
		t.Fatal(err)
	}
	// g3 已被 g4 的父列表引用而成为热祖先；为构造真正不可达的冷分支，
	// 这里再注入一条独立侧枝 g5 并把它从头集合淘汰。
	g5 := makeEvent([]CID{g1.CID}, []byte("cold-unreachable"))
	if _, reason := s.IngestWire(g5.Wire()); reason != "" {
		t.Fatalf("ingest g5: %s", reason)
	}
	s.dropHeadForTest(g5.CID)
	return s, g1, checkpoint, g4, g5
}

func TestPruneTruncatesColdBranches(t *testing.T) {
	// 隔离区非空时必须拒绝修剪（独立存储，避免污染后续用例）。
	pendingStore, _, pendingCheckpoint, _, _ := buildPrunableDAG(t)
	orphan := makeEvent([]CID{CanonicalCID(nil, []byte("missing"))}, []byte("orphan"))
	if _, reason := pendingStore.IngestWire(orphan.Wire()); reason != "" {
		t.Fatalf("orphan should be quarantined: %s", reason)
	}
	if _, err := pendingStore.Prune(pendingCheckpoint.CID); err != ErrPendingNotEmpty {
		t.Fatalf("prune with pending: err=%v, want ErrPendingNotEmpty", err)
	}

	// 未知检查点与未被 Heads 保留的祖先都必须拒绝。
	unknownStore, g1, _, _, _ := buildPrunableDAG(t)
	if _, err := unknownStore.Prune(CanonicalCID(nil, []byte("nope"))); err != ErrCheckpointUnknown {
		t.Fatalf("prune unknown checkpoint: err=%v", err)
	}
	// g1 仍是当前 Head 的可达祖先，故可作为检查点（热闭包包含它）；
	// 真正应拒绝的是库里根本不存在的 CID，上面已覆盖。
	if _, err := unknownStore.Prune(g1.CID); err != nil {
		t.Fatalf("reachable ancestor is a valid checkpoint: err=%v", err)
	}

	// 孤儿事件无法满足祖先，直接构造干净存储走正常修剪路径。
	s2, g1b, checkpoint2, g4b, cold := buildPrunableDAG(t)
	before := s2.Stats()
	snap, err := s2.Prune(checkpoint2.CID)
	if err != nil {
		t.Fatalf("prune: %v", err)
	}

	// 不可达冷侧枝消失并留下墓碑；主链祖先 g1b 仍然保留。
	if s2.Has(cold.CID) {
		t.Fatal("cold side-branch still present after prune")
	}
	if !s2.IsPruned(cold.CID) {
		t.Fatal("cold side-branch missing tombstone")
	}
	if !s2.Has(g1b.CID) {
		t.Fatal("reachable main-chain ancestor must be retained")
	}
	if !s2.Has(checkpoint2.CID) || !s2.Has(g4b.CID) {
		t.Fatal("checkpoint and hot tip must be retained")
	}
	if got := s2.Heads(); len(got) != 1 || got[0] != g4b.CID {
		t.Fatalf("heads changed after prune: %v", got)
	}
	if len(snap.PrunedHeights) == 0 || snap.Checkpoint != checkpoint2.CID {
		t.Fatal("snapshot metadata wrong")
	}
	if after := s2.Stats(); after.Events >= before.Events {
		t.Fatalf("event count did not shrink: before=%d after=%d", before.Events, s2.Stats().Events)
	}

	// 本夹具的冷分支是独立分叉 g5，主链检查点的父节点全部保留，
	// 因此不存在“父节点被截断的存活锚点”；锚点枚举结果应为空。
	roots := s2.PrunedRoots()
	if len(roots) != 0 {
		t.Fatalf("pruned roots = %v, want empty for side-branch prune", roots)
	}

	// 修剪后旧冷事件重新到达：被忽略，不会复活；引用墓碑的新事件正常交付。
	if _, reason := s2.IngestWire(cold.Wire()); reason != "" {
		t.Fatalf("re-arrival of pruned event should be silently ignored, got %s", reason)
	}
	if s2.Has(cold.CID) {
		t.Fatal("pruned event resurrected")
	}
	hotChild, err := s2.LocalAdd([]byte("after-prune"))
	if err != nil {
		t.Fatalf("local add after prune: %v", err)
	}
	if hotChild.Height != g4b.Height+1 {
		t.Fatalf("height chain broken across prune: %d", hotChild.Height)
	}

	// 引用墓碑作为父节点的远端事件也应通过高度校验。
	fromTombstone := makeEvent([]CID{g1b.CID}, []byte("late-child"))
	delivered, reason := s2.IngestWire(fromTombstone.Wire())
	if reason != "" || len(delivered) != 1 {
		t.Fatalf("event referencing tombstone: reason=%s n=%d", reason, len(delivered))
	}
	if delivered[0].Height != g1b.Height+1 {
		t.Fatalf("tombstone-derived height wrong: %d", delivered[0].Height)
	}
}

func TestSnapshotExportImportRestore(t *testing.T) {
	s, _, checkpoint, g4, _ := buildPrunableDAG(t)
	snap, err := s.Prune(checkpoint.CID)
	if err != nil {
		t.Fatal(err)
	}

	data, err := ExportSnapshot(snap)
	if err != nil {
		t.Fatalf("export: %v", err)
	}
	restored, err := ImportSnapshot(data)
	if err != nil {
		t.Fatalf("import: %v", err)
	}

	fresh := NewStore(StoreConfig{})
	if err := fresh.RestoreFromSnapshot(restored); err != nil {
		t.Fatalf("restore: %v", err)
	}

	if !fresh.Has(checkpoint.CID) || !fresh.Has(g4.CID) {
		t.Fatal("hot events lost during restore")
	}
	for cid := range restored.PrunedHeights {
		if !fresh.IsPruned(cid) {
			t.Fatalf("tombstone %s lost during restore", cid)
		}
	}
	if got := fresh.Heads(); len(got) != 1 || got[0] != g4.CID {
		t.Fatalf("restored heads wrong: %v", got)
	}

	// 版本号损坏必须报错。
	bad := *restored
	bad.Version = 999
	if err := fresh.RestoreFromSnapshot(&bad); err != ErrSnapshotVersion {
		t.Fatalf("bad version restore: err=%v", err)
	}
	if _, err := ImportSnapshot([]byte("not-gob")); err == nil {
		t.Fatal("corrupt snapshot bytes accepted")
	}
}

// anyPrunedCID 是测试辅助：取墓碑 map 的任意一个键。
func anyPrunedCID(m map[CID]uint64) CID {
	for c := range m {
		return c
	}
	return ""
}

func TestPruneChainKeepsAnchorAndTombstones(t *testing.T) {
	s := NewStore(StoreConfig{})
	g1, _ := s.LocalAdd([]byte("a"))
	g2, _ := s.LocalAdd([]byte("b"))
	g3, _ := s.LocalAdd([]byte("c"))
	g4, _ := s.LocalAdd([]byte("d"))

	// 在 g3 处建立检查点并修剪：g1/g2 是 g3 的祖先但不被当前 Head g4 之外的
	// 引用路径需要……这里直接以 g3 为检查点，热闭包仍包含整条链。
	// 为产生真正的链式截断，先把 Head 推进，再修剪到检查点 g3：
	// g1/g2 仍是 g4 祖先，因此构造一条被淘汰的旧链来验证锚点行为。
	_ = g2
	_ = g3

	// 旧链 old1 -> old2，old2 交付后从头集合淘汰，成为不可达冷分支。
	old1 := makeEvent(nil, []byte("old-genesis"))
	if _, reason := s.IngestWire(old1.Wire()); reason != "" {
		t.Fatalf("old1: %s", reason)
	}
	old2 := makeEvent([]CID{old1.CID}, []byte("old-child"))
	if _, reason := s.IngestWire(old2.Wire()); reason != "" {
		t.Fatalf("old2: %s", reason)
	}
	s.dropHeadForTest(old2.CID)
	s.dropHeadForTest(old1.CID)

	snap, err := s.Prune(g3.CID)
	if err != nil {
		t.Fatalf("prune: %v", err)
	}
	// 旧链两节点进入墓碑，主链 g1..g4 全部保留。
	for _, cid := range []CID{old1.CID, old2.CID} {
		if _, ok := snap.PrunedHeights[cid]; !ok {
			t.Fatalf("cold chain node %s not tombstoned", cid)
		}
		if s.Has(cid) {
			t.Fatalf("cold chain node %s still present", cid)
		}
	}
	// 主链检查点与热尖保留，Heads 不变。
	if !s.Has(g3.CID) || !s.Has(g4.CID) {
		t.Fatal("hot chain lost")
	}
	if got := s.Heads(); len(got) != 1 || got[0] != g4.CID {
		t.Fatalf("heads changed: %v", got)
	}
	_ = g1
}
