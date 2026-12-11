package policystore

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
)

// 快照文件格式：JSON 编码的扁平节点列表，每个节点携带完整
// 路径与本地规则。写快照采用 临时文件 + fsync + rename，
// 崩溃任意时刻磁盘上要么是老快照要么是新快照，不会出现
// 半写状态。

type snapshotFile struct {
	Epoch uint64         `json:"epoch"`
	Nodes []snapshotNode `json:"nodes"`
}

type snapshotNode struct {
	Path  string `json:"path"`
	Rules []Rule `json:"rules,omitempty"`
}

func snapshotPath(dir string) string { return filepath.Join(dir, "snapshot.json") }

// writeSnapshot 将当前树序列化到磁盘并原子替换旧快照。
// 调用方须持有锁（读锁即可）。
func (s *Store) writeSnapshotLocked() error {
	sf := snapshotFile{Epoch: s.epoch}
	var walk func(n *node, path string)
	walk = func(n *node, path string) {
		sn := snapshotNode{Path: path}
		for _, r := range n.rules {
			sn.Rules = append(sn.Rules, r)
		}
		if len(sn.Rules) > 0 || path != "/" {
			sf.Nodes = append(sf.Nodes, sn)
		}
		for name, child := range n.children {
			walk(child, path+"/"+name)
		}
	}
	walk(s.root, "")
	for i := range sf.Nodes {
		if sf.Nodes[i].Path == "" {
			sf.Nodes[i].Path = "/"
		}
	}

	data, err := json.Marshal(sf)
	if err != nil {
		return err
	}
	tmp := snapshotPath(s.dir) + ".tmp"
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}
	if _, err := f.Write(data); err != nil {
		f.Close()
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmp, snapshotPath(s.dir)); err != nil {
		return err
	}
	return syncDir(s.dir)
}

// loadSnapshot 读取快照并重建树。快照不存在时返回空树。
func loadSnapshot(dir string) (*node, uint64, error) {
	root := newNode("", nil)
	data, err := os.ReadFile(snapshotPath(dir))
	if err != nil {
		if os.IsNotExist(err) {
			return root, 0, nil
		}
		return nil, 0, err
	}
	var sf snapshotFile
	if err := json.Unmarshal(data, &sf); err != nil {
		// 快照损坏不应发生（rename 原子性保证），但即使发生
		// 也退化为空快照 + 全量 WAL 重放之外的安全报错，
		// 绝不加载半份状态。
		return nil, 0, fmt.Errorf("policystore: corrupt snapshot: %w", err)
	}
	for _, sn := range sf.Nodes {
		parts, err := splitPath(sn.Path)
		if err != nil {
			return nil, 0, err
		}
		n := root.ensure(parts)
		for _, r := range sn.Rules {
			if n.rules == nil {
				n.rules = make(map[string]Rule)
			}
			n.rules[r.Principal] = r
		}
	}
	return root, sf.Epoch, nil
}

func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}
