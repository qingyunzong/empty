# policystore

并发安全、崩溃可恢复的持久化策略存储：资源树 + 授权规则继承 +
有效权限查询，WAL/快照持久化。

## 用法

```go
s, _ := policystore.Open("/var/lib/policy")
defer s.Close()

// 规则沿子树继承，离资源最近的规则优先
s.SetRule("/org", "alice", policystore.Allow, 1)
s.SetRule("/org/eng", "alice", policystore.Deny, 2)
s.RevokeRule("/org/eng", "alice", 3)          // 撤销后恢复继承 /org 的 Allow
s.MoveSubtree("/org/eng", "/archive")         // 原子迁移子树挂载点

eff, _ := s.EffectivePermission("/org/eng/svc", "alice")

s.Snapshot() // 可选：写快照并截断 WAL，加速下次重启
```

## 设计要点

- **并发**：`sync.RWMutex` 保护树结构；继承缓存经 `atomic.Pointer`
  发布，读路径无锁化，`-race` 下零数据竞争。
- **一致性**：同一 (节点, 主体) 的规则版本必须严格递增，过期版本
  被拒绝（`ErrStaleVersion`），崩溃重放与乱序提交下版本严格一致。
- **崩溃恢复**：变更先写 WAL（单次 `write(2)`，无用户态缓冲，
  进程强杀不丢已确认数据）再应用内存；重启时加载快照并按序重放
  WAL，尾部撕裂记录在 CRC 校验失败处截断。`WithSyncWrites(true)`
  可升级为逐条 fsync 以抵御整机掉电。
- **性能**（单核，i7-1360P）：混合负载（90% 查询 + 10% 写入）
  约 120 万 ops/s；纯查询约 1090 万 ops/s；纯写入（含 WAL）
  约 130 万 ops/s。

## 测试

```sh
go test -race ./policystore/          # 继承语义 / 崩溃恢复 / 并发
go test -run=NONE -bench=. ./policystore/
```
