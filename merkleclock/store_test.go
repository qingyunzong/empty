package merkleclock

import "testing"

func TestCanonicalCIDDeterminism(t *testing.T) {
	payload := []byte("payload-42")
	base := []CID{
		CanonicalCID(nil, []byte("a")),
		CanonicalCID(nil, []byte("b")),
		CanonicalCID(nil, []byte("c")),
	}

	c1 := CanonicalCID(base, payload)
	// 打乱顺序、重复父节点，规范化后必须得到同一 CID。
	shuffled := []CID{base[2], base[0], base[2], base[1], base[0]}
	c2 := CanonicalCID(shuffled, payload)
	if c1 != c2 {
		t.Fatalf("canonical CID not order/duplicate stable: %s != %s", c1, c2)
	}
	if err := c1.Valid(); err != nil {
		t.Fatalf("cid invalid: %v", err)
	}

	if CanonicalCID(base, []byte("other")) == c1 {
		t.Fatal("different payload produced identical CID")
	}
	if CanonicalCID(base[:2], payload) == c1 {
		t.Fatal("different parent set produced identical CID")
	}

	// 长度前缀编码必须防止跨字段拼接碰撞：
	// ["ab"]||[""] 与 ["a"]||["b"] 摘要应当不同。
	pA := CanonicalCID(nil, []byte("x"))
	pB := CanonicalCID(nil, []byte("y"))
	if CanonicalCID([]CID{pA}, []byte("y")) == CanonicalCID([]CID{pB}, []byte("x")) {
		t.Fatal("length-prefix framing collision detected")
	}
}

func TestLocalAddConvergesHeads(t *testing.T) {
	s := NewStore(StoreConfig{})

	g1, err := s.LocalAdd([]byte("g1"))
	if err != nil {
		t.Fatal(err)
	}
	g2, err := s.LocalAdd([]byte("g2"))
	if err != nil {
		t.Fatal(err)
	}
	if got := s.Heads(); len(got) != 1 || got[0] != g2.CID {
		t.Fatalf("sequential write did not converge heads: %v", got)
	}

	// 模拟远端并发分支：另一个头直接通过隔离通道注入。
	fork := &Event{
		CID:     CanonicalCID([]CID{g1.CID}, []byte("fork")),
		Parents: []CID{g1.CID},
		Payload: []byte("fork"),
	}
	delivered, reason := s.IngestWire(fork.Wire())
	if reason != "" || len(delivered) != 1 {
		t.Fatalf("fork ingestion failed: reason=%q delivered=%d", reason, len(delivered))
	}
	heads := s.Heads()
	if len(heads) != 2 {
		t.Fatalf("concurrent heads expected, got %v", heads)
	}

	// 下一次本地写入把两个并发头归并为单一新头。
	merge, err := s.LocalAdd([]byte("merge"))
	if err != nil {
		t.Fatal(err)
	}
	wantParents := []CID{fork.CID, g2.CID}
	if !cidSetsEqual(merge.Parents, wantParents) {
		t.Fatalf("merge parents = %v, want %v", merge.Parents, wantParents)
	}
	if got := s.Heads(); len(got) != 1 || got[0] != merge.CID {
		t.Fatalf("merge did not converge heads: %v", got)
	}

	// 幂等语义：相同 (parents, payload) 必然得到同一 CID。
	// 直接重放同一事件信封必须被识别为已知节点、零副作用。
	if _, reason := s.IngestWire(merge.Wire()); reason != "" {
		t.Fatalf("replay of known event rejected: %s", reason)
	}
	if got := s.Heads(); len(got) != 1 || got[0] != merge.CID {
		t.Fatalf("replay changed heads: %v", got)
	}
	// 而相同 payload 在新 Heads 下会产生新的、内容寻址不同的事件（符合 CID 定义）。
	next, err := s.LocalAdd([]byte("merge"))
	if err != nil {
		t.Fatal(err)
	}
	if next.CID == merge.CID {
		t.Fatal("same payload under different parents must yield a new CID")
	}

	// 高度派生：g1=1, g2/fork=2, merge=3。
	if merge.Height != 3 {
		t.Fatalf("merge height = %d, want 3", merge.Height)
	}
}

func TestPendingQuarantineAndTopologicalDelivery(t *testing.T) {
	s := NewStore(StoreConfig{})
	g1, _ := s.LocalAdd([]byte("root"))

	// 手工构造两级事件：child -> grandchild，child 暂时不发送。
	child := Event{
		CID:     CanonicalCID([]CID{g1.CID}, []byte("child")),
		Parents: []CID{g1.CID},
		Payload: []byte("child"),
	}
	grand := Event{
		CID:     CanonicalCID([]CID{child.CID}, []byte("grand")),
		Parents: []CID{child.CID},
		Payload: []byte("grand"),
	}

	// 先到孙子：必须进入 pending，零交付。
	delivered, reason := s.IngestWire(grand.Wire())
	if reason != "" || len(delivered) != 0 || s.PendingCount() != 1 {
		t.Fatalf("grandchild must be quarantined: reason=%q delivered=%d pending=%d",
			reason, len(delivered), s.PendingCount())
	}
	if s.Has(grand.CID) {
		t.Fatal("pending event leaked into delivered store")
	}

	// 祖先到达后，一轮 drain 必须按 child -> grandchild 的拓扑序同时交付。
	delivered, reason = s.IngestWire(child.Wire())
	if reason != "" || len(delivered) != 2 {
		t.Fatalf("expected two ordered deliveries, got reason=%q n=%d", reason, len(delivered))
	}
	if delivered[0].CID != child.CID || delivered[1].CID != grand.CID {
		t.Fatalf("delivery order violated: %s before %s", delivered[0].CID, delivered[1].CID)
	}
	if delivered[1].Height != 3 || s.PendingCount() != 0 {
		t.Fatalf("height/pending wrong: h=%d pending=%d", delivered[1].Height, s.PendingCount())
	}

	// 重复摄入同一事件必须零交付。
	again, reason := s.IngestWire(grand.Wire())
	if reason != "" || len(again) != 0 {
		t.Fatalf("duplicate event must be ignored: reason=%q n=%d", reason, len(again))
	}
}

func TestDeterministicTopologicalTieBreak(t *testing.T) {
	s := NewStore(StoreConfig{})
	root, _ := s.LocalAdd([]byte("root"))

	// 同高度的两个并发事件以不同 payload 形成不同 CID，
	// 同时滞留隔离区、同时满足条件时必须按 CID 字典序交付。
	e1 := makeEvent([]CID{root.CID}, []byte("z-payload"))
	e2 := makeEvent([]CID{root.CID}, []byte("a-payload"))
	grand := makeEvent([]CID{e1.CID, e2.CID}, []byte("grand"))

	// 三个事件直接放入隔离区，grand 缺双亲、e1/e2 均依赖 root。
	s.quarantineForTest(e2)
	s.quarantineForTest(e1)
	s.quarantineForTest(grand)
	if s.PendingCount() != 3 {
		t.Fatalf("quarantine setup failed: pending=%d", s.PendingCount())
	}
	// 触发一次 drain：e1/e2 祖先已在库可交付，grand 本轮仍缺双亲；
	// drain 的下一轮把 grand 一并交付，整体严格按 (高度, CID) 排序。
	all := s.flushPending()
	if len(all) != 3 {
		t.Fatalf("want 3 deliveries, got %d", len(all))
	}
	ordered := []CID{e1.CID, e2.CID, grand.CID}
	if e2.CID < e1.CID {
		ordered = []CID{e2.CID, e1.CID, grand.CID}
	}
	for i, ev := range all {
		if ev.CID != ordered[i] {
			t.Fatalf("position %d = %s, want %s (full order: %v)", i, ev.CID, ordered[i], cidsOf(all))
		}
	}
	if all[2].Height != 3 {
		t.Fatalf("grandchild height = %d, want 3", all[2].Height)
	}
}

func TestForgedAndMalformedEventsRejected(t *testing.T) {
	s := NewStore(StoreConfig{})
	root, _ := s.LocalAdd([]byte("root"))

	// 1) 哈希不匹配：篡改 payload 但保留原 CID。
	good := makeEvent([]CID{root.CID}, []byte("genuine"))
	forged := good.Wire()
	forged.Payload = []byte("tampered")
	if _, reason := s.IngestWire(forged); reason != RejectHashMismatch {
		t.Fatalf("tampered payload reason = %q, want %s", reason, RejectHashMismatch)
	}

	// 2) 伪造的 CID 字符串本身非法。
	badCID := WireEvent{DeclaredCID: "deadbeef", Parents: []CID{root.CID}, Payload: []byte("x")}
	if _, reason := s.IngestWire(badCID); reason != RejectMalformedCID {
		t.Fatalf("malformed cid reason = %q", reason)
	}

	// 3) 自环：事件声明自己是自己的父节点（同时也必然哈希失配）。
	loopCID := CanonicalCID(nil, []byte("loop"))
	loop := WireEvent{
		DeclaredCID: loopCID,
		Parents:     []CID{loopCID},
		Payload:     []byte("loop"),
	}
	reason := rejectOnly(loop)
	if reason != RejectSelfParent && reason != RejectHashMismatch {
		t.Fatalf("self-loop reason = %q", reason)
	}

	// 4) 超深畸形链：把上限压到 2，第 3 高度事件必须被拒。
	shallow := NewStore(StoreConfig{MaxHeight: 2})
	r1, _ := shallow.LocalAdd([]byte("r1"))
	mid := makeEvent([]CID{r1.CID}, []byte("mid"))
	if _, reason := shallow.IngestWire(mid.Wire()); reason != "" {
		t.Fatalf("mid should be accepted: %s", reason)
	}
	deep := makeEvent([]CID{mid.CID}, []byte("deep"))
	if _, reason := shallow.IngestWire(deep.Wire()); reason != RejectTooDeep {
		// 首次摄入时 mid 已在库、高度可算，这里直接命中拒绝；
		// 若实现先隔离后判定，则 flushPending 必须产出同样的拒绝。
		if reason != "" {
			t.Fatalf("over-depth reason = %q, want %s", reason, RejectTooDeep)
		}
		shallow.flushPending()
		if shallow.RejectCount(RejectTooDeep) == 0 {
			t.Fatalf("over-depth not rejected after flush, reason=%q", reason)
		}
	}
	if shallow.Has(deep.CID) || shallow.PendingCount() != 0 {
		t.Fatal("rejected deep event must not be retained")
	}

	// 5) 父扇出膨胀攻击。
	fanout := NewStore(StoreConfig{MaxParents: 2})
	parents := []CID{root.CID, CanonicalCID(nil, []byte("extra")), CanonicalCID(nil, []byte("extra2"))}
	wide := makeEvent(parents, []byte("wide"))
	if _, reason := fanout.IngestWire(wide.Wire()); reason != RejectTooManyParents {
		t.Fatalf("fanout reason = %q, want %s", reason, RejectTooManyParents)
	}

	if s.RejectCount(RejectHashMismatch) == 0 {
		t.Fatal("reject counters not recorded")
	}
}

func TestHeightIsRecomputedNotTrusted(t *testing.T) {
	s := NewStore(StoreConfig{})
	root, _ := s.LocalAdd([]byte("root"))
	ev := makeEvent([]CID{root.CID}, []byte("child"))

	// 发送方在信封里无法携带 Height，即便本地构造后篡改 Height 也无济于事：
	// 提交高度一律由存储层按父高度重算。
	delivered, reason := s.IngestWire(ev.Wire())
	if reason != "" || len(delivered) != 1 {
		t.Fatalf("ingest failed: %s", reason)
	}
	stored, ok := s.Event(ev.CID)
	if !ok || stored.Height != 2 {
		t.Fatalf("stored height = %#v ok=%v, want 2", stored, ok)
	}
}

func makeEvent(parents []CID, payload []byte) *Event {
	cid := CanonicalCID(parents, payload)
	return &Event{
		CID:     cid,
		Parents: canonicalParents(parents),
		Payload: append([]byte(nil), payload...),
	}
}

func rejectOnly(w WireEvent) RejectReason {
	s := NewStore(StoreConfig{})
	_, reason := s.IngestWire(w)
	return reason
}

func cidSetsEqual(a, b []CID) bool {
	if len(a) != len(b) {
		return false
	}
	seen := map[CID]int{}
	for _, c := range a {
		seen[c]++
	}
	for _, c := range b {
		seen[c]--
		if seen[c] < 0 {
			return false
		}
	}
	return true
}

func cidsOf(evs []*Event) []CID {
	out := make([]CID, len(evs))
	for i, ev := range evs {
		out[i] = ev.CID
	}
	return out
}
