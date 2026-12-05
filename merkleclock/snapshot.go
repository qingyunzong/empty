package merkleclock

import (
	"bytes"
	"encoding/gob"
)

// flushPending 重新扫描隔离区并交付当前所有祖先已集齐的事件。
// 超深畸形链只有在其父事件到达、高度可计算时才能被确定性拒绝，
// 该方法主要供测试验证该拒绝路径，正常摄入路径内部已自动 drain。
func (s *Store) flushPending() []*Event {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.drainLocked()
}

// quarantineForTest 绕过正常摄入路径，把一个形状合法的事件直接放入隔离区，
// 供测试确定性构造“多个祖先同时缺失、同时到齐”的批量交付场景。
func (s *Store) quarantineForTest(ev *Event) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.pending[ev.CID] = ev
}

// dropHeadForTest 从当前 Heads 中移除指定头节点但保留事件体，
// 模拟该分支在全网检查点之后被淘汰、不再被任何 Head 引用的冷分支。
func (s *Store) dropHeadForTest(cid CID) {
	s.mu.Lock()
	defer s.mu.Unlock()
	delete(s.heads, cid)
}

// addHeadForTest 把一个已交付事件重新标记为当前 Head，供测试构造特定头集合。
func (s *Store) addHeadForTest(cid CID) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if _, ok := s.events[cid]; ok {
		s.heads[cid] = struct{}{}
	}
}

// Prune 在确认检查点已交付、属于当前热子图且隔离区为空后，截断所有不被
// 当前 Heads 引用的冷分支历史，返回可离线归档的快照。修剪是确定性的：
// 热子图事件与 Heads 保持不变；被截断祖先以墓碑形式继续参与后续事件的
// 父引用与高度校验，修剪后新到达的冷祖先副本会被直接忽略而不会“复活”。
func (s *Store) Prune(checkpoint CID) (*Snapshot, error) {
	s.mu.Lock()
	defer s.mu.Unlock()

	if len(s.pending) != 0 {
		return nil, ErrPendingNotEmpty
	}
	if _, ok := s.events[checkpoint]; !ok {
		return nil, ErrCheckpointUnknown
	}

	// 从全部 Heads 反向遍历，计算仍被引用的热事件闭包。
	retained := make(map[CID]struct{})
	queue := s.headsListLocked()
	for _, cid := range queue {
		retained[cid] = struct{}{}
	}
	for len(queue) > 0 {
		cid := queue[0]
		queue = queue[1:]
		ev, ok := s.events[cid]
		if !ok {
			continue // 墓碑祖先没有事件体，闭包在此终止。
		}
		for _, p := range ev.Parents {
			if _, ok := retained[p]; ok {
				continue
			}
			if _, ok := s.events[p]; !ok {
				continue // 已是修剪墓碑，闭包边界。
			}
			retained[p] = struct{}{}
			queue = append(queue, p)
		}
	}
	if _, ok := retained[checkpoint]; !ok {
		return nil, ErrCheckpointUnknown
	}

	snap := &Snapshot{
		Version:       snapshotVersion,
		Checkpoint:    checkpoint,
		Heads:         s.headsListLocked(),
		PrunedHeights: make(map[CID]uint64),
	}
	for cid, h := range s.pruned {
		snap.PrunedHeights[cid] = h
	}

	for cid, ev := range s.events {
		if _, keep := retained[cid]; keep {
			cp := *ev
			cp.Parents = append([]CID(nil), ev.Parents...)
			cp.Payload = append([]byte(nil), ev.Payload...)
			snap.RetainedEvents = append(snap.RetainedEvents, cp)
			continue
		}
		snap.PrunedHeights[cid] = ev.Height
	}

	// 原子切换到修剪后的存储视图。
	freshEvents := make(map[CID]*Event, len(retained))
	for cid := range retained {
		ev := s.events[cid]
		cp := *ev
		cp.Parents = append([]CID(nil), ev.Parents...)
		cp.Payload = append([]byte(nil), ev.Payload...)
		freshEvents[cid] = &cp
	}
	s.events = freshEvents
	s.pruned = snap.PrunedHeights
	return snap, nil
}

// ExportSnapshot 将快照编码为自描述的 gob 字节流，可写入边缘节点的冷存储。
func ExportSnapshot(snap *Snapshot) ([]byte, error) {
	var buf bytes.Buffer
	if err := gob.NewEncoder(&buf).Encode(snap); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

// ImportSnapshot 解码 ExportSnapshot 产生的字节流并校验版本。
func ImportSnapshot(data []byte) (*Snapshot, error) {
	var snap Snapshot
	if err := gob.NewDecoder(bytes.NewReader(data)).Decode(&snap); err != nil {
		return nil, err
	}
	if snap.Version != snapshotVersion {
		return nil, ErrSnapshotVersion
	}
	return &snap, nil
}

// RestoreFromSnapshot 从冷快照重建存储视图：仅恢复热子图事件、检查点头集合
// 与冷祖先墓碑。恢复后节点仍可继续参与反熵同步，对缺失热事件正常补拉，
// 而已归档冷分支不会被重新引入。
func (s *Store) RestoreFromSnapshot(snap *Snapshot) error {
	if snap.Version != snapshotVersion {
		return ErrSnapshotVersion
	}
	s.mu.Lock()
	defer s.mu.Unlock()

	events := make(map[CID]*Event, len(snap.RetainedEvents))
	for i := range snap.RetainedEvents {
		ev := snap.RetainedEvents[i]
		cp := ev
		cp.Parents = append([]CID(nil), ev.Parents...)
		cp.Payload = append([]byte(nil), ev.Payload...)
		events[ev.CID] = &cp
	}
	pruned := make(map[CID]uint64, len(snap.PrunedHeights))
	for cid, h := range snap.PrunedHeights {
		pruned[cid] = h
	}
	heads := make(map[CID]struct{}, len(snap.Heads))
	for _, cid := range snap.Heads {
		heads[cid] = struct{}{}
	}
	s.events = events
	s.pending = make(map[CID]*Event)
	s.pruned = pruned
	s.heads = heads
	s.rejects = make(map[RejectReason]int64)
	return nil
}
