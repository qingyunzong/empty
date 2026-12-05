package merkleclock

import (
	"errors"
	"sort"
	"sync"
)

const (
	// DefaultMaxParents 限制单个事件可声明的父节点数量，抵御父扇出膨胀攻击。
	DefaultMaxParents = 64
	// DefaultMaxHeight 限制因果链高度，拦截超深畸形父链造成的资源耗尽。
	DefaultMaxHeight = uint64(1_000_000)
	// snapshotVersion 标识快照二进制格式版本。
	snapshotVersion = 1
)

var (
	// ErrHeightLimit 在事件高度超过 MaxHeight 时返回。
	ErrHeightLimit = errors.New("merkleclock: event exceeds max height")
	// ErrCheckpointUnknown 在检查点 CID 不存在或未被保留时返回。
	ErrCheckpointUnknown = errors.New("merkleclock: checkpoint unknown or not retained")
	// ErrPendingNotEmpty 在仍有缺失祖先的隔离事件时拒绝修剪。
	ErrPendingNotEmpty = errors.New("merkleclock: pending quarantine not empty, refusing prune")
	// ErrSnapshotVersion 在快照版本不受支持时返回。
	ErrSnapshotVersion = errors.New("merkleclock: unsupported snapshot version")
)

// StoreConfig 配置 DAG 存储的防御性上限。零值字段会在 NewStore 中填充默认值。
type StoreConfig struct {
	MaxParents int
	MaxHeight  uint64
}

// Stats 是存储的可观测快照，全部为只读计数。
type Stats struct {
	Events  int
	Pending int
	Pruned  int
	Heads   int
	Rejects map[RejectReason]int64
}

// Snapshot 是一次全网检查点修剪产生的冷归档快照。
// RetainedEvents 保留检查点之后仍被当前 Heads 引用的热子图；
// PrunedHeights 记录被截断冷祖先的 CID 及其高度，用于继续校验后来事件的
// 父引用与高度，而无需重新拉取已归档历史。
type Snapshot struct {
	Version        int
	Checkpoint     CID
	Heads          []CID
	RetainedEvents []Event
	PrunedHeights  map[CID]uint64
}

// Store 是并发安全的内容寻址因果 DAG 存储。
// 已交付事件、pending 隔离区、修剪墓碑与当前 Heads 全部在同一把锁内维护，
// 保证“写入—校验—交付—收敛 Heads”作为一个原子状态机推进。
type Store struct {
	mu sync.Mutex

	maxParents int
	maxHeight  uint64

	// events 存放所有已通过完整因果校验并交付的事件，含修剪后保留的锚点。
	events map[CID]*Event
	// pending 存放形状合法但仍有祖先缺失的隔离事件，绝不向上层交付。
	pending map[CID]*Event
	// pruned 记录已截断冷祖先 CID -> 高度。
	pruned map[CID]uint64
	// heads 是当前 Merkle Clock 的并发头集合。
	heads map[CID]struct{}

	rejects map[RejectReason]int64
}

// NewStore 创建一个空 DAG 存储。
func NewStore(cfg StoreConfig) *Store {
	if cfg.MaxParents <= 0 {
		cfg.MaxParents = DefaultMaxParents
	}
	if cfg.MaxHeight == 0 {
		cfg.MaxHeight = DefaultMaxHeight
	}
	return &Store{
		maxParents: cfg.MaxParents,
		maxHeight:  cfg.MaxHeight,
		events:     make(map[CID]*Event),
		pending:    make(map[CID]*Event),
		pruned:     make(map[CID]uint64),
		heads:      make(map[CID]struct{}),
		rejects:    make(map[RejectReason]int64),
	}
}

// MaxHeight 返回存储配置的链高上限。
func (s *Store) MaxHeight() uint64 { return s.maxHeight }

// LocalAdd 执行一次本地写入：以当前全部并发 Heads 作为有序父列表，
// 计算规范化 CID，原子地将 Heads 收敛为 {newCID}。
// 本地事件在写入瞬间即满足全部因果前序，直接交付。
func (s *Store) LocalAdd(payload []byte) (*Event, error) {
	s.mu.Lock()
	defer s.mu.Unlock()

	parents := s.headsListLocked()
	height := uint64(1)
	for _, p := range parents {
		if h := s.eventHeightLocked(p) + 1; h > height {
			height = h
		}
	}
	if height > s.maxHeight {
		return nil, ErrHeightLimit
	}
	cid := CanonicalCID(parents, payload)
	if ev, ok := s.events[cid]; ok {
		// 完全相同的写入幂等：内容已交付，直接返回既有事件。
		return ev, nil
	}
	ev := &Event{
		CID:     cid,
		Parents: parents,
		Payload: append([]byte(nil), payload...),
		Height:  height,
	}
	s.events[cid] = ev
	for _, p := range parents {
		delete(s.heads, p)
	}
	s.heads[cid] = struct{}{}
	return ev, nil
}

// IngestWire 摄入一个网络事件信封。
// 返回本次新完成交付的事件列表（按确定性拓扑序），供协调器在锁外回调上层；
// 重复事件与进入隔离区的事件返回空列表。畸形事件返回拒绝原因且不落盘任何状态。
func (s *Store) IngestWire(w WireEvent) (delivered []*Event, reason RejectReason) {
	s.mu.Lock()
	defer s.mu.Unlock()

	ev, reason := validateShape(w, s.maxParents)
	if reason != "" {
		s.rejects[reason]++
		return nil, reason
	}
	if s.knownLocked(ev.CID) {
		return nil, ""
	}
	s.pending[ev.CID] = ev
	return s.drainLocked(), ""
}

// drainLocked 反复扫描隔离区，把祖先已集齐的事件按确定性拓扑序提交，
// 直到没有新的事件可以交付。提交时重算高度（不信任任何远端声明）。
func (s *Store) drainLocked() []*Event {
	var delivered []*Event
	for {
		type readyItem struct {
			ev     *Event
			height uint64
		}
		var batch []readyItem
		for cid, ev := range s.pending {
			height, ok := s.readyHeightLocked(ev)
			if !ok {
				continue
			}
			if height > s.maxHeight {
				// 超深畸形链：确定性拒绝并移出隔离区，
				// 其子代继续滞留，不影响其它健康分支交付。
				delete(s.pending, cid)
				s.rejects[RejectTooDeep]++
				continue
			}
			batch = append(batch, readyItem{ev: ev, height: height})
		}
		if len(batch) == 0 {
			return delivered
		}
		sort.Slice(batch, func(i, j int) bool {
			if batch[i].height != batch[j].height {
				return batch[i].height < batch[j].height
			}
			return batch[i].ev.CID < batch[j].ev.CID
		})
		for _, item := range batch {
			ev := item.ev
			if _, stillPending := s.pending[ev.CID]; !stillPending {
				continue
			}
			ev.Height = item.height
			delete(s.pending, ev.CID)
			s.events[ev.CID] = ev
			for _, p := range ev.Parents {
				delete(s.heads, p)
			}
			s.heads[ev.CID] = struct{}{}
			delivered = append(delivered, ev)
		}
	}
}

// readyHeightLocked 返回事件可提交时的高度；ok 为 false 表示仍有祖先缺失。
func (s *Store) readyHeightLocked(ev *Event) (uint64, bool) {
	height := uint64(1)
	for _, p := range ev.Parents {
		ph, ok := s.knownHeightLocked(p)
		if !ok {
			return 0, false
		}
		if ph+1 > height {
			height = ph + 1
		}
	}
	return height, true
}

func (s *Store) knownLocked(cid CID) bool {
	if _, ok := s.events[cid]; ok {
		return true
	}
	_, ok := s.pruned[cid]
	return ok
}

// knownHeightLocked 查询已交付事件或修剪墓碑的高度。
func (s *Store) knownHeightLocked(cid CID) (uint64, bool) {
	if ev, ok := s.events[cid]; ok {
		return ev.Height, true
	}
	h, ok := s.pruned[cid]
	return h, ok
}

func (s *Store) eventHeightLocked(cid CID) uint64 {
	h, _ := s.knownHeightLocked(cid)
	return h
}

func (s *Store) headsListLocked() []CID {
	out := make([]CID, 0, len(s.heads))
	for cid := range s.heads {
		out = append(out, cid)
	}
	sortCIDs(out)
	return out
}

// Heads 返回当前头集合的有序副本。
func (s *Store) Heads() []CID {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.headsListLocked()
}

// Event 返回已交付事件的副本；pending 与未知 CID 返回 false。
func (s *Store) Event(cid CID) (*Event, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	ev, ok := s.events[cid]
	if !ok {
		return nil, false
	}
	cp := *ev
	cp.Parents = append([]CID(nil), ev.Parents...)
	cp.Payload = append([]byte(nil), ev.Payload...)
	return &cp, true
}

// Has 报告 CID 是否已作为完整事件交付（含修剪锚点）。
func (s *Store) Has(cid CID) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, ok := s.events[cid]
	return ok
}

// IsPruned 报告 CID 是否属于被截断的冷祖先墓碑。
func (s *Store) IsPruned(cid CID) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, ok := s.pruned[cid]
	return ok
}

// Knows 报告 CID 是否为本地已知节点（已交付或已修剪墓碑）。
func (s *Store) Knows(cid CID) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.knownLocked(cid)
}

// PendingCount 返回隔离区中等待祖先的事件数。
func (s *Store) PendingCount() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	return len(s.pending)
}

// RejectCount 返回各类防御性拒绝的累计计数。
func (s *Store) RejectCount(reason RejectReason) int64 {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.rejects[reason]
}

// PrunedRoots 返回修剪锚点：仍在热子图中、但至少一个父节点已被截断的事件。
func (s *Store) PrunedRoots() []CID {
	s.mu.Lock()
	defer s.mu.Unlock()
	var roots []CID
	for cid, ev := range s.events {
		for _, p := range ev.Parents {
			if _, ok := s.pruned[p]; ok {
				roots = append(roots, cid)
				break
			}
		}
	}
	sortCIDs(roots)
	return roots
}

// Stats 返回存储计数快照。
func (s *Store) Stats() Stats {
	s.mu.Lock()
	defer s.mu.Unlock()
	rejects := make(map[RejectReason]int64, len(s.rejects))
	for k, v := range s.rejects {
		rejects[k] = v
	}
	return Stats{
		Events:  len(s.events),
		Pending: len(s.pending),
		Pruned:  len(s.pruned),
		Heads:   len(s.heads),
		Rejects: rejects,
	}
}
