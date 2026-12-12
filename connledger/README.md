# connledger — 持久化连接账本

`connledger` 是面向接入代理控制面的、崩溃安全的多租户活跃连接账本。
它把“每个租户当前有哪些连接”作为唯一事实来源，活跃计数恒等于连接集合大小，
因此在任意强杀/掉电重启后都不会出现计数负漂移、超限连接漏拦截或半写阻断加载。

## 设计要点

- **分片无竞态**：按租户名做 FNV-1a 哈希，落入固定 2 的幂数量的分片；每个分片
  一把互斥锁、独立的 WAL 文件。不同租户的并发操作互不阻塞，限额检查与插入在
  同一把锁内原子完成，租户上限绝不可能被突破。
- **集合即计数**：内存态 `tenant.conns map[connID]struct{}` 是唯一真相，
  `Active()` 永远返回 `len(conns)`。计数从不单独落盘，重启后由事件重放重建，
  从结构上杜绝负漂移。
- **校验和 WAL**：每次变更追加一条带 CRC32 校验和的帧。帧头 16 字节、字段不
  重叠；损坏/半写的尾部在打开时被精确定位并截断，绝不阻断加载。
- **两阶段快照压缩**：先在锁内轮转出生成屏障段，再无锁原子写快照
  （临时文件 + fsync + rename + 目录 fsync），最后锁内删除屏障之前的旧段。
  崩溃发生在任意阶段，重放都幂等，状态严格守恒。
- **写缓冲合并**：每分片 64 KiB 内存写缓冲，把大量小写合并为少量 `write`
  系统调用，这是单核高吞吐的关键。
- **三档持久化策略**：`SyncEveryOp`（每条 fsync）、`SyncInterval`（后台定时
  fsync，默认 10ms）、`SyncNever`（交给 OS 页缓存）。任何模式下守恒性都成立，
  差异仅是崩溃时最多丢失一个同步窗口内的已确认变更。
- **进程级互斥**：打开目录时用非阻塞 `flock` 加锁，禁止两个进程同时打开同一
  账本，避免双写互踩。

## 文件布局

```
<dir>/
  LOCK                  # flock 进程互斥
  wal-<shard>-<seq>.log # 每个分片的追加 WAL 段，seq 递增、旧段不可变
  snap-<shard>.bin      # 每个分片的最新快照（原子替换）
```

## 恢复流程

1. 加目录锁，清理上次崩溃遗留的 `*.tmp` 临时文件。
2. 每个分片先加载快照（CRC 或分片号不合法则忽略并删除，回退到纯 WAL）。
3. 按 seq 顺序重放所有 WAL 段；遇到第一个坏帧/半写帧即在该边界停止并截断。
4. 重放操作全部基于集合幂等：acquire 插入、release/kick 删除、limit 覆盖。
5. 打开末段继续追加；没有段则新建 seq=1 的段。

## 性能

在 13th Gen i7-1360P 上、`GOMAXPROCS=1` 实测（见 `bench_test.go`）：

- 纯内存写缓冲模式（`SyncNever`）：约 **300 万 ops/s**，每操作 1 次小分配。
- 默认周期 fsync 模式（`SyncInterval`，10ms）：约 **110 万 ops/s**。

均显著高于 85 万 ops/s 的目标。`SyncEveryOp` 的吞吐由磁盘 fsync 延迟决定，
适用于要求每条变更都掉电不丢的场景。

## 最小用法

```go
import "prescreen.local/ps-18182dff9c/connledger"

l, err := connledger.Open("/var/lib/connledger", connledger.Config{})
if err != nil { /* ... */ }
defer l.Close()

_ = l.SetLimit("tenant-a", 10000)
if err := l.Acquire("tenant-a", "conn-1"); errors.Is(err, connledger.ErrLimitExceeded) {
    // 已达租户上限，拒绝建连
}
_ = l.Release("tenant-a", "conn-1")
```
