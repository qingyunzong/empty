package policystore

import (
	"errors"
	"fmt"
	"os"
	"sync"
)

// Store 是并发安全的持久化策略存储。
//
// 并发模型：读写互斥锁保护树结构；写操作先追加 WAL 再应用
// 进内存并推进全局 epoch（使所有继承缓存失效）；读操作仅持
// 读锁，缓存通过原子指针发布，全程无数据竞争。
//
// 崩溃恢复：Open 时先加载快照，再按序重放 WAL，尾部撕裂
// 记录在 CRC 校验失败处截断。由于变更严格按 写日志 -> 应用
// 内存 的顺序提交，重启后的继承视图与已确认的规则版本严格
// 一致。
type Store struct {
	dir  string
	mu   sync.RWMutex
	root *node
	// epoch 全局代际，任何改树操作（规则变更/撤销/子树迁移）
	// 都会使其递增，从而惰性失效所有节点的继承缓存。
	epoch uint64
	wal   *wal
	// syncWrites 为 true 时每条 WAL 记录写后 fsync（可抵御
	// 整机掉电，吞吐大幅下降）；默认 false 已可抵御进程强杀。
	syncWrites bool
	closed     bool
}

// Option 配置 Store。
type Option func(*Store)

// WithSyncWrites 开启逐条 fsync 的强持久化模式。
func WithSyncWrites(sync bool) Option {
	return func(s *Store) { s.syncWrites = sync }
}

// Open 打开（必要时创建）位于 dir 的存储，并执行崩溃恢复。
func Open(dir string, opts ...Option) (*Store, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}
	s := &Store{dir: dir}
	for _, o := range opts {
		o(s)
	}
	root, epoch, err := loadSnapshot(dir)
	if err != nil {
		return nil, err
	}
	s.root = root
	s.epoch = epoch
	w, err := openWAL(dir, s.replayRecord)
	if err != nil {
		return nil, err
	}
	s.wal = w
	return s, nil
}

// Close 关闭存储（落盘并关闭日志文件）。
func (s *Store) Close() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return nil
	}
	s.closed = true
	if err := s.wal.sync(); err != nil {
		return err
	}
	return s.wal.close()
}

// Sync 强制将 WAL fsync 到磁盘。
func (s *Store) Sync() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.wal.sync()
}

// replayRecord 在 Open 期间按序重放一条 WAL 记录。
func (s *Store) replayRecord(payload []byte) error {
	if len(payload) == 0 {
		return errors.New("policystore: empty wal record")
	}
	d := walDecoder{buf: payload[1:]}
	switch payload[0] {
	case opSetRule:
		path, err := d.str()
		if err != nil {
			return err
		}
		principal, err := d.str()
		if err != nil {
			return err
		}
		effect, err := d.u8()
		if err != nil {
			return err
		}
		version, err := d.u64()
		if err != nil {
			return err
		}
		parts, err := splitPath(path)
		if err != nil {
			return err
		}
		_, err = s.applySetRule(parts, Rule{Principal: principal, Effect: Effect(effect), Version: version}, true)
		return err
	case opRevoke:
		path, err := d.str()
		if err != nil {
			return err
		}
		principal, err := d.str()
		if err != nil {
			return err
		}
		version, err := d.u64()
		if err != nil {
			return err
		}
		parts, err := splitPath(path)
		if err != nil {
			return err
		}
		_, err = s.applyRevoke(parts, principal, version, true)
		return err
	case opMove:
		src, err := d.str()
		if err != nil {
			return err
		}
		dstParent, err := d.str()
		if err != nil {
			return err
		}
		srcParts, err := splitPath(src)
		if err != nil {
			return err
		}
		dstParts, err := splitPath(dstParent)
		if err != nil {
			return err
		}
		return s.applyMove(srcParts, dstParts, true)
	default:
		return fmt.Errorf("policystore: unknown wal op %d", payload[0])
	}
}

// SetRule 在 path 节点上为主体设置规则。version 必须高于该
// (节点, 主体) 已生效的版本。父节点缺失时自动创建。
func (s *Store) SetRule(path, principal string, effect Effect, version uint64) error {
	parts, err := splitPath(path)
	if err != nil {
		return err
	}
	r := Rule{Principal: principal, Effect: effect, Version: version}
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.wal.append(s.wal.encodeSetRule(path, r)); err != nil {
		return err
	}
	if s.syncWrites {
		if err := s.wal.sync(); err != nil {
			return err
		}
	}
	changed, err := s.applySetRule(parts, r, false)
	if err != nil {
		return err
	}
	if changed {
		s.epoch++
	}
	return nil
}

// RevokeRule 撤销 path 节点上某主体的规则，version 语义同 SetRule。
func (s *Store) RevokeRule(path, principal string, version uint64) error {
	parts, err := splitPath(path)
	if err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.wal.append(s.wal.encodeRevoke(path, principal, version)); err != nil {
		return err
	}
	if s.syncWrites {
		if err := s.wal.sync(); err != nil {
			return err
		}
	}
	changed, err := s.applyRevoke(parts, principal, version, false)
	if err != nil {
		return err
	}
	if changed {
		s.epoch++
	}
	return nil
}

// MoveSubtree 将 srcPath 子树整体迁移挂载到 dstParentPath 之下，
// 保留子树根节点名。迁移是原子的：WAL 单条记录 + 单次指针换挂，
// 不存在半生效状态。目标下已存在同名子树或目标位于源子树内时
// 返回错误。
func (s *Store) MoveSubtree(srcPath, dstParentPath string) error {
	srcParts, err := splitPath(srcPath)
	if err != nil {
		return err
	}
	dstParts, err := splitPath(dstParentPath)
	if err != nil {
		return err
	}
	if len(srcParts) == 0 {
		return errors.New("policystore: cannot move root")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.applyMoveCheck(srcParts, dstParts); err != nil {
		return err
	}
	if err := s.wal.append(s.wal.encodeMove(srcPath, dstParentPath)); err != nil {
		return err
	}
	if s.syncWrites {
		if err := s.wal.sync(); err != nil {
			return err
		}
	}
	if err := s.applyMove(srcParts, dstParts, false); err != nil {
		return err
	}
	s.epoch++
	return nil
}

// EffectivePermissions 返回 path 节点的有效权限视图
// （主体 -> 效果），即祖先链规则按最近优先合并的结果。
func (s *Store) EffectivePermissions(path string) (map[string]Effect, error) {
	parts, err := splitPath(path)
	if err != nil {
		return nil, err
	}
	s.mu.RLock()
	defer s.mu.RUnlock()
	n := s.root.lookup(parts)
	if n == nil {
		return nil, fmt.Errorf("policystore: node %q not found", path)
	}
	eff := n.effective(s.epoch)
	// 拷贝一份返回，避免调用方持有内部缓存。
	out := make(map[string]Effect, len(eff))
	for p, e := range eff {
		out[p] = e
	}
	return out, nil
}

// EffectivePermission 查询单个主体在 path 处的有效权限。
func (s *Store) EffectivePermission(path, principal string) (Effect, bool, error) {
	parts, err := splitPath(path)
	if err != nil {
		return Deny, false, err
	}
	s.mu.RLock()
	defer s.mu.RUnlock()
	n := s.root.lookup(parts)
	if n == nil {
		return Deny, false, fmt.Errorf("policystore: node %q not found", path)
	}
	eff := n.effective(s.epoch)
	e, ok := eff[principal]
	return e, ok, nil
}

// Snapshot 将当前全树写入快照并截断 WAL。可在运行时随时调用。
func (s *Store) Snapshot() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.writeSnapshotLocked(); err != nil {
		return err
	}
	return s.wal.reset()
}

// ---- 内部应用逻辑（调用方须持有写锁，或在 Open 恢复期间）----

func (s *Store) applySetRule(parts []string, r Rule, replay bool) (bool, error) {
	n := s.root.ensure(parts)
	return n.setRule(r, replay)
}

func (s *Store) applyRevoke(parts []string, principal string, version uint64, replay bool) (bool, error) {
	n := s.root.lookup(parts)
	if n == nil {
		if replay {
			return false, nil
		}
		return false, fmt.Errorf("policystore: node not found")
	}
	return n.revokeRule(principal, version, replay)
}

// applyMoveCheck 校验迁移合法性（不修改树）。
func (s *Store) applyMoveCheck(srcParts, dstParts []string) error {
	src := s.root.lookup(srcParts)
	if src == nil {
		return fmt.Errorf("policystore: source subtree not found")
	}
	dst := s.root.lookup(dstParts)
	if dst == nil {
		return fmt.Errorf("policystore: destination parent not found")
	}
	if dst.isDescendantOf(src) {
		return fmt.Errorf("policystore: cannot move subtree into itself")
	}
	if _, exists := dst.children[src.name]; exists {
		return fmt.Errorf("policystore: destination already has child %q", src.name)
	}
	return nil
}

// applyMove 执行迁移。replay 模式下源已不在原父节点时视为
// 崩溃边界已应用，幂等跳过。
func (s *Store) applyMove(srcParts, dstParts []string, replay bool) error {
	src := s.root.lookup(srcParts)
	dst := s.root.lookup(dstParts)
	if src == nil || dst == nil {
		if replay {
			// 源已不在原路径：记录已生效过（例如崩溃后重复
			// 重放同一日志不可能发生，此分支防御快照边界）。
			if dst != nil {
				if _, ok := dst.children[srcParts[len(srcParts)-1]]; ok {
					return nil
				}
			}
			return fmt.Errorf("policystore: wal move replay failed")
		}
		return fmt.Errorf("policystore: move failed")
	}
	if err := s.applyMoveCheck(srcParts, dstParts); err != nil {
		if replay {
			return nil
		}
		return err
	}
	delete(src.parent.children, src.name)
	src.parent = dst
	dst.children[src.name] = src
	return nil
}
