package merkleclock

import (
	"context"
	"fmt"
	"sync"
	"testing"
	"time"
)

// recorder 是线程安全的上层应用替身，记录每个节点的交付序列。
type recorder struct {
	mu    sync.Mutex
	seen  map[CID]int
	order []CID
}

func newRecorder() *recorder {
	return &recorder{seen: make(map[CID]int)}
}

func (r *recorder) deliver(ev *Event) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.seen[ev.CID]++
	r.order = append(r.order, ev.CID)
}

func (r *recorder) count(cid CID) int {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.seen[cid]
}

func (r *recorder) total() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	return len(r.order)
}

type testNode struct {
	id    PeerID
	coord *Coordinator
	rec   *recorder
}

func interval60() time.Duration { return 60 * time.Millisecond }

func startCluster(t *testing.T, mesh *Mesh, n int, interval time.Duration) ([]*testNode, context.CancelFunc) {
	t.Helper()
	ctx, cancel := context.WithCancel(context.Background())
	nodes := make([]*testNode, n)
	for i := 0; i < n; i++ {
		rec := newRecorder()
		store := NewStore(StoreConfig{})
		coord := NewCoordinator(CoordinatorConfig{
			Store:            store,
			Transport:        mesh.Transport(PeerID(fmt.Sprintf("node-%d", i))),
			Deliver:          rec.deliver,
			AnnounceInterval: interval,
			WantTimeout:      250 * time.Millisecond,
		})
		coord.Start(ctx)
		nodes[i] = &testNode{id: coord.transport.ID(), coord: coord, rec: rec}
	}
	return nodes, cancel
}

func stopCluster(cancel context.CancelFunc, nodes []*testNode) {
	cancel()
	for _, n := range nodes {
		n.coord.Stop()
	}
}

// eventually 在 timeout 内反复检查条件，超时用 fail 输出当前状态。
func eventually(t *testing.T, timeout time.Duration, fail func() string, ok func() bool) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if ok() {
			return
		}
		time.Sleep(10 * time.Millisecond)
	}
	t.Fatalf("condition not met within %s: %s", timeout, fail())
}

func allHeads(nodes []*testNode) [][]CID {
	out := make([][]CID, len(nodes))
	for i, n := range nodes {
		out[i] = n.coord.Store().Heads()
	}
	return out
}

func sameHeadSet(a, b []CID) bool {
	if len(a) != len(b) {
		return false
	}
	seen := map[CID]bool{}
	for _, c := range a {
		seen[c] = true
	}
	for _, c := range b {
		if !seen[c] {
			return false
		}
	}
	return true
}

// assertCausalOrder 校验交付序列中每个事件的父节点（若本地存在）
// 都在它之前交付，且同批交付满足高度顺序。
func assertCausalOrder(t *testing.T, n *testNode) {
	t.Helper()
	store := n.coord.Store()
	position := make(map[CID]int)
	n.rec.mu.Lock()
	order := append([]CID(nil), n.rec.order...)
	n.rec.mu.Unlock()
	for i, cid := range order {
		position[cid] = i
	}
	for _, cid := range order {
		ev, ok := store.Event(cid)
		if !ok {
			t.Fatalf("%s: delivered event %s missing from store", n.id, cid)
		}
		for _, p := range ev.Parents {
			pp, ok := position[p]
			if !ok {
				continue // 修剪墓碑祖先不在交付序列中，属预期。
			}
			if pp >= position[cid] {
				t.Fatalf("%s: causal order violated, parent %s (pos %d) not before child %s (pos %d)",
					n.id, p, pp, cid, position[cid])
			}
		}
	}
}

func assertNoDuplicateDelivery(t *testing.T, n *testNode) {
	t.Helper()
	n.rec.mu.Lock()
	defer n.rec.mu.Unlock()
	for cid, times := range n.rec.seen {
		if times != 1 {
			t.Fatalf("%s: event %s delivered %d times", n.id, cid, times)
		}
	}
}

func TestPartitionForkReconnectFullConvergence(t *testing.T) {
	mesh := NewMesh()
	nodes, cancel := startCluster(t, mesh, 3, interval60())
	defer stopCluster(cancel, nodes)

	// 初始共同历史，等待全集群收敛。
	for i := 0; i < 3; i++ {
		if _, err := nodes[0].coord.AddLocal([]byte(fmt.Sprintf("shared-%d", i))); err != nil {
			t.Fatal(err)
		}
	}
	eventTotal := 3
	eventually(t, 3*time.Second,
		func() string { return fmt.Sprintf("initial convergence heads=%v", allHeads(nodes)) },
		func() bool {
			for _, n := range nodes {
				if n.rec.total() != eventTotal {
					return false
				}
			}
			return true
		})

	// 长期分区：node-0 单独一组，node-1/node-2 一组，两组各自产生复杂分叉。
	mesh.Block("node-0", "node-1")
	mesh.Block("node-0", "node-2")
	time.Sleep(2 * interval60())

	for i := 0; i < 8; i++ {
		if _, err := nodes[0].coord.AddLocal([]byte(fmt.Sprintf("island-A-%d", i))); err != nil {
			t.Fatal(err)
		}
		if _, err := nodes[(i%2)+1].coord.AddLocal([]byte(fmt.Sprintf("island-B-%d", i))); err != nil {
			t.Fatal(err)
		}
		eventTotal += 2
	}
	// 分区内允许反熵，给两个岛各自一点收敛时间。
	time.Sleep(5 * interval60())
	if nodes[0].rec.total() != 3+8 || nodes[1].rec.total() != 3+8 || nodes[2].rec.total() != 3+8 {
		t.Fatalf("partition leakage: totals=%d,%d,%d",
			nodes[0].rec.total(), nodes[1].rec.total(), nodes[2].rec.total())
	}

	// 重连：反熵头交换 + BFS 补拉必须让三个节点全量收敛为同一头集合。
	mesh.Unblock("node-0", "node-1")
	mesh.Unblock("node-0", "node-2")
	eventually(t, 5*time.Second,
		func() string { return fmt.Sprintf("post-reconnect heads=%v", allHeads(nodes)) },
		func() bool {
			base := nodes[0].coord.Store().Heads()
			if nodes[0].rec.total() != eventTotal || len(base) == 0 {
				return false
			}
			for _, n := range nodes[1:] {
				if !sameHeadSet(base, n.coord.Store().Heads()) || n.rec.total() != eventTotal {
					return false
				}
			}
			return true
		})

	// 重连后再写一次，全集群应归并到同一个新头，验证合并节点路径。
	mergeEv, err := nodes[1].coord.AddLocal([]byte("post-merge"))
	if err != nil {
		t.Fatal(err)
	}
	eventTotal++
	eventually(t, 3*time.Second,
		func() string { return fmt.Sprintf("merge heads=%v", allHeads(nodes)) },
		func() bool {
			for _, n := range nodes {
				heads := n.coord.Store().Heads()
				if len(heads) != 1 || heads[0] != mergeEv.CID || n.rec.total() != eventTotal {
					return false
				}
			}
			return true
		})

	for _, n := range nodes {
		assertCausalOrder(t, n)
		assertNoDuplicateDelivery(t, n)
		if n.coord.Store().PendingCount() != 0 {
			t.Fatalf("%s pending not drained: %d", n.id, n.coord.Store().PendingCount())
		}
	}
}

func TestOutOfOrderDeliveryPreservesCausalOrder(t *testing.T) {
	mesh := NewMesh()
	// 抖动上限大于广播间隔，消息大量乱序到达。
	mesh.SetJitter(120*time.Millisecond, 42)
	nodes, cancel := startCluster(t, mesh, 4, 40*time.Millisecond)
	defer stopCluster(cancel, nodes)

	const writes = 40
	for i := 0; i < writes; i++ {
		writer := nodes[i%len(nodes)]
		if _, err := writer.coord.AddLocal([]byte(fmt.Sprintf("noisy-%d", i))); err != nil {
			t.Fatal(err)
		}
		if i%7 == 0 {
			time.Sleep(30 * time.Millisecond)
		}
	}

	eventually(t, 12*time.Second,
		func() string { return fmt.Sprintf("jitter heads=%v", allHeads(nodes)) },
		func() bool {
			base := nodes[0].coord.Store().Heads()
			for _, n := range nodes {
				if !sameHeadSet(base, n.coord.Store().Heads()) ||
					n.rec.total() != writes || n.coord.Store().PendingCount() != 0 {
					return false
				}
			}
			return len(base) > 0
		})

	for _, n := range nodes {
		assertCausalOrder(t, n)
		assertNoDuplicateDelivery(t, n)
	}
}

func TestForgedEventRejectedOverNetwork(t *testing.T) {
	mesh := NewMesh()
	nodes, cancel := startCluster(t, mesh, 2, interval60())
	defer stopCluster(cancel, nodes)

	good, err := nodes[0].coord.AddLocal([]byte("genuine"))
	if err != nil {
		t.Fatal(err)
	}
	eventually(t, 2*time.Second,
		func() string { return "genuine event never propagated" },
		func() bool { return nodes[1].rec.count(good.CID) == 1 })

	// 攻击者向 node-1 直接推送哈希失配的伪造信封。
	forged := good.Wire()
	forged.Payload = []byte("malicious-rewrite")
	if err := mesh.Transport("node-0").Send(context.Background(), "node-1", Message{
		Kind: MsgEvent, From: "attacker", To: "node-1", Event: forged,
	}); err != nil {
		t.Fatal(err)
	}

	// 自环伪造节点。
	loopCID := CanonicalCID(nil, []byte("self"))
	loop := WireEvent{DeclaredCID: loopCID, Parents: []CID{loopCID}, Payload: []byte("self")}
	if err := mesh.Transport("node-0").Send(context.Background(), "node-1", Message{
		Kind: MsgEvent, From: "attacker", To: "node-1", Event: loop,
	}); err != nil {
		t.Fatal(err)
	}

	eventually(t, time.Second,
		func() string { return "reject counters not updated" },
		func() bool {
			return nodes[1].coord.Store().RejectCount(RejectHashMismatch) > 0 &&
				nodes[1].coord.Store().RejectCount(RejectSelfParent) > 0
		})

	if nodes[1].rec.total() != 1 {
		t.Fatalf("forged event delivered: total=%d", nodes[1].rec.total())
	}
	if got := nodes[1].coord.Store().Heads(); len(got) != 1 || got[0] != good.CID {
		t.Fatalf("heads polluted by forgery: %v", got)
	}
}

func TestNoDuplicateDeliveryUnderLongRun(t *testing.T) {
	mesh := NewMesh()
	mesh.SetJitter(40*time.Millisecond, 7)
	nodes, cancel := startCluster(t, mesh, 3, 50*time.Millisecond)
	defer stopCluster(cancel, nodes)

	const writers = 30
	for i := 0; i < writers; i++ {
		if _, err := nodes[i%3].coord.AddLocal([]byte(fmt.Sprintf("dup-%d", i))); err != nil {
			t.Fatal(err)
		}
	}
	eventually(t, 12*time.Second,
		func() string { return fmt.Sprintf("long-run heads=%v", allHeads(nodes)) },
		func() bool {
			for _, n := range nodes {
				if n.rec.total() != writers {
					return false
				}
			}
			return true
		})

	// 再多跑几个反熵周期，重复的 announce/want/event 不允许产生二次交付。
	time.Sleep(500 * time.Millisecond)
	for _, n := range nodes {
		assertNoDuplicateDelivery(t, n)
		if n.rec.total() != writers {
			t.Fatalf("%s delivery count drifted to %d", n.id, n.rec.total())
		}
	}
}

func TestPrunedNodeRejoinsAndConverges(t *testing.T) {
	mesh := NewMesh()
	nodes, cancel := startCluster(t, mesh, 3, interval60())
	defer stopCluster(cancel, nodes)

	for i := 0; i < 6; i++ {
		if _, err := nodes[0].coord.AddLocal([]byte(fmt.Sprintf("early-%d", i))); err != nil {
			t.Fatal(err)
		}
	}
	eventually(t, 3*time.Second,
		func() string { return "early history not replicated" },
		func() bool {
			for _, n := range nodes {
				if n.rec.total() != 6 {
					return false
				}
			}
			return true
		})

	store2 := nodes[2].coord.Store()
	// 制造一条不可达冷侧枝：从某个旧祖先分叉，交付后从头集合淘汰，
	// 这样检查点修剪才会真正产生墓碑。
	tip := store2.Heads()[0]
	oldParent := tip
	for depth := 0; depth < 3; depth++ {
		ev, ok := store2.Event(oldParent)
		if !ok || len(ev.Parents) == 0 {
			break
		}
		oldParent = ev.Parents[0]
	}
	cold := makeEvent([]CID{oldParent}, []byte("cold-side-branch"))
	if _, reason := store2.IngestWire(cold.Wire()); reason != "" {
		t.Fatalf("seed cold branch: %s", reason)
	}
	store2.dropHeadForTest(cold.CID)
	store2.addHeadForTest(tip)

	checkpoint := store2.Heads()[0]
	snap, err := store2.Prune(checkpoint)
	if err != nil {
		t.Fatal(err)
	}
	if len(snap.PrunedHeights) == 0 {
		t.Fatal("expected non-empty tombstone set after pruning unreachable branch")
	}
	data, err := ExportSnapshot(snap)
	if err != nil {
		t.Fatal(err)
	}

	// 模拟边缘节点冷重启：仅从快照恢复，历史冷分支不再保留。
	restored, err := ImportSnapshot(data)
	if err != nil {
		t.Fatal(err)
	}
	rebootStore := NewStore(StoreConfig{})
	if err := rebootStore.RestoreFromSnapshot(restored); err != nil {
		t.Fatal(err)
	}
	rebootRec := newRecorder()
	reboot := NewCoordinator(CoordinatorConfig{
		Store:            rebootStore,
		Transport:        mesh.Transport("node-2"),
		Deliver:          rebootRec.deliver,
		AnnounceInterval: interval60(),
		WantTimeout:      250 * time.Millisecond,
	})
	nodes[2].coord.Stop()
	nodes[2].coord = reboot
	nodes[2].rec = rebootRec
	reboot.Start(context.Background())

	// 重启后继续产生新事件，全集群（含修剪节点）必须重新收敛到同一 Heads。
	for i := 0; i < 5; i++ {
		if _, err := nodes[i%2].coord.AddLocal([]byte(fmt.Sprintf("late-%d", i))); err != nil {
			t.Fatal(err)
		}
	}
	eventually(t, 5*time.Second,
		func() string { return fmt.Sprintf("post-reboot heads=%v", allHeads(nodes)) },
		func() bool {
			base := nodes[0].coord.Store().Heads()
			for _, n := range nodes {
				if !sameHeadSet(base, n.coord.Store().Heads()) {
					return false
				}
			}
			return len(base) > 0
		})

	// 修剪节点的墓碑仍在，冷祖先没有被重新拉回。
	if rebootStore.IsPruned(anyPrunedCID(restored.PrunedHeights)) == false {
		t.Fatal("tombstones lost after reboot")
	}
	if rebootStore.PendingCount() != 0 {
		t.Fatalf("pending after reboot: %d", rebootStore.PendingCount())
	}
	assertCausalOrder(t, nodes[2])
}
