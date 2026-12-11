// Package policystore 提供并发安全、崩溃可恢复的持久化策略存储。
//
// 资源以树形组织，授权规则挂载在节点上并沿子树继承；
// 距离资源最近的规则优先（子节点覆盖祖先）。所有变更先写
// 预写日志（WAL）再应用进内存，快照用于加速重启恢复，
// 任意时刻进程被强杀后重启都能恢复到与规则版本严格一致的
// 全树继承视图。
package policystore

import (
	"errors"
	"fmt"
	"strings"
	"sync/atomic"
)

// Effect 表示一条授权规则的效果。
type Effect uint8

const (
	// Deny 显式拒绝，同时会屏蔽祖先链上更靠外的 Allow。
	Deny Effect = 0
	// Allow 显式允许。
	Allow Effect = 1
)

func (e Effect) String() string {
	if e == Allow {
		return "allow"
	}
	return "deny"
}

// Rule 是挂载在某个节点上、针对某个主体的一条授权规则。
type Rule struct {
	Principal string
	Effect    Effect
	// Version 由调用方提供的单调递增版本号；同一 (节点, 主体)
	// 只接受版本严格递增的规则，过期版本会被拒绝，保证崩溃
	// 重放与并发乱序提交下规则版本严格一致。
	Version uint64
}

// ErrStaleVersion 表示提交的规则版本不高于已生效版本。
var ErrStaleVersion = errors.New("policystore: stale rule version")

// node 是资源树节点。树结构仅允许在持有 Store 写锁时修改、
// 读锁时遍历；cache 通过 atomic.Pointer 发布，读路径无锁化。
type node struct {
	name     string
	parent   *node
	children map[string]*node
	rules    map[string]Rule // principal -> rule
	// cache 缓存本节点的有效权限视图，epoch 与 Store.epoch
	// 不一致时视为失效。用 atomic.Pointer 保证读锁下并发
	// 填充缓存不存在数据竞争。
	cache atomic.Pointer[cacheEntry]
}

type cacheEntry struct {
	epoch uint64
	eff   map[string]Effect
}

func newNode(name string, parent *node) *node {
	return &node{
		name:     name,
		parent:   parent,
		children: make(map[string]*node),
	}
}

// splitPath 将 "/a/b/c" 形式的路径拆成段。根路径为 "/"。
func splitPath(path string) ([]string, error) {
	if path == "" || path[0] != '/' {
		return nil, fmt.Errorf("policystore: invalid path %q", path)
	}
	if path == "/" {
		return nil, nil
	}
	parts := strings.Split(path[1:], "/")
	for _, p := range parts {
		if p == "" || p == "." || p == ".." {
			return nil, fmt.Errorf("policystore: invalid path %q", path)
		}
	}
	return parts, nil
}

// lookup 沿路径查找节点，不存在时返回 nil。
func (n *node) lookup(parts []string) *node {
	cur := n
	for _, p := range parts {
		next, ok := cur.children[p]
		if !ok {
			return nil
		}
		cur = next
	}
	return cur
}

// ensure 沿路径查找节点，缺失时按需创建（用于 WAL 重放与
// 自动建父节点，重放过程与正常写入路径完全一致，保证确定性）。
func (n *node) ensure(parts []string) *node {
	cur := n
	for _, p := range parts {
		next, ok := cur.children[p]
		if !ok {
			next = newNode(p, cur)
			cur.children[p] = next
		}
		cur = next
	}
	return cur
}

// isDescendantOf 报告 n 是否位于 anc 的子树内（含自身）。
func (n *node) isDescendantOf(anc *node) bool {
	for cur := n; cur != nil; cur = cur.parent {
		if cur == anc {
			return true
		}
	}
	return false
}

// effective 计算节点的有效权限视图：从根到本节点逐层合并，
// 离本节点最近的规则覆盖祖先规则。结果按 epoch 缓存。
func (n *node) effective(epoch uint64) map[string]Effect {
	if c := n.cache.Load(); c != nil && c.epoch == epoch {
		return c.eff
	}
	// 收集 根->本节点 的链。
	var chain []*node
	for cur := n; cur != nil; cur = cur.parent {
		chain = append(chain, cur)
	}
	eff := make(map[string]Effect, len(n.rules))
	for i := len(chain) - 1; i >= 0; i-- {
		for p, r := range chain[i].rules {
			eff[p] = r.Effect
		}
	}
	n.cache.Store(&cacheEntry{epoch: epoch, eff: eff})
	return eff
}

// setRule 应用一条规则；replay 为重放模式（允许等版本幂等应用）。
// 返回是否真正改变了状态。
func (n *node) setRule(r Rule, replay bool) (bool, error) {
	if n.rules == nil {
		n.rules = make(map[string]Rule)
	}
	if old, ok := n.rules[r.Principal]; ok {
		switch {
		case r.Version > old.Version:
			// 正常推进。
		case replay && r.Version == old.Version && r.Effect == old.Effect:
			return false, nil // 崩溃前已应用，幂等跳过。
		default:
			return false, fmt.Errorf("%w: %s@%s have v%d, got v%d",
				ErrStaleVersion, r.Principal, n.name, old.Version, r.Version)
		}
	}
	n.rules[r.Principal] = r
	return true, nil
}

// revokeRule 撤销某主体的规则。版本语义与 setRule 相同：
// 撤销记录的版本必须高于该主体当前规则版本。
func (n *node) revokeRule(principal string, version uint64, replay bool) (bool, error) {
	old, ok := n.rules[principal]
	if !ok {
		if replay {
			return false, nil
		}
		return false, fmt.Errorf("policystore: no rule for %q at node %q", principal, n.name)
	}
	if version <= old.Version {
		if replay && version == old.Version {
			return false, nil // 幂等。
		}
		return false, fmt.Errorf("%w: revoke %s@%s have v%d, got v%d",
			ErrStaleVersion, principal, n.name, old.Version, version)
	}
	delete(n.rules, principal)
	return true, nil
}
