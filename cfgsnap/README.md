# cfgsnap — 崩溃安全的持久化配置快照包

`cfgsnap` 是一个可直接 `import` 的 Go 包，面向“多协程并发提交多命名空间批量
配置变更、按历史版本读取不可变快照、回滚到指定版本”的配置中心场景，解决三类
强杀重启后的典型故障：

- **半提交泄露**：批量写入只生效了一部分；
- **版本号倒退/复用**：重启后 revision 回退或重复；
- **回滚目标残缺**：回滚过程被杀死后处于新旧状态混合。

导入路径：`prescreen.local/ps-edc28b6440/cfgsnap`，仅依赖 Go 标准库。

## 核心保证

| 需求 | 实现机制 |
| --- | --- |
| 批提交严格原子 | 每个批次在 WAL 中写为若干 entry 帧 + 恰好一个 commit 帧；恢复时只重放完整的 entry+commit 组 |
| 任意崩溃后无半提交 | 帧带长度前缀 + CRC32 校验，末尾撕裂帧被识别并物理截断；无 commit 帧的 entry 一律丢弃 |
| 版本号单调不倒退 | 所有写者经单一 `commitMu` 串行分配 revision，WAL 恢复还会校验 revision 连续无空洞 |
| 历史快照完整可追溯 | 内存 MVCC：每个 key 维护不可变 revision 版本链，旧版本永不覆盖、永不回收 |
| 回滚不残缺 | 回滚 diff 作为**一个原子批次**走与普通提交相同的提交路径，崩溃后只可能是回滚前或完整回滚后 |
| 高并发零竞态 | 写者串行、读者仅持命名空间读锁；全部测试在 `-race` 下通过；进程间用 `flock` 排他锁防双开 |
| 已确认提交不丢 | 默认每次提交 `fsync`（含目录同步），commit 帧落盘成功后才对外可见 |

## 目录布局

```
<data-dir>/
  store.lock              # flock 排他进程锁
  wal/
    segment-00000000000000000000.wal
    segment-00000000000000000001.wal   # 64MiB 滚动，已封分段不可变
```

帧格式：`uint32 帧长 | uint32 CRC32-IEEE | 类型 | 载荷`。entry 载荷与 commit
载荷各自带 FNV-1a 摘要，恢复时双重校验，任何已封分段损坏直接报错拒绝打开，
只有最后一个分段允许出现撕裂尾巴并被截断。

## 快速上手

```go
store, err := cfgsnap.Open("/var/lib/config-center")
if err != nil { return err }
defer store.Close()

rev, err := store.Commit(ctx, []cfgsnap.Entry{
    {Namespace: "payments", Key: "endpoint", Value: []byte("https://v2")},
    {Namespace: "auth",     Key: "issuer",   Value: []byte("idp")},
})

val, ok, err := store.Get("payments", "endpoint", 0)   // 0 = 当前版本
old, _, _   := store.Get("payments", "endpoint", rev)  // 任意历史版本
snap, _     := store.SnapshotAt("payments", rev)       // 整命名空间不可变快照

newRev, err := store.Rollback(ctx, rev)                // 原子回滚，产生新版本号
```

## API 概览

- `Open(dir, ...Option) (*Store, error)`
- `(*Store).Commit(ctx, []Entry) (rev uint64, err error)`：原子批次
- `(*Store).Get(namespace, key, rev) (value, ok, error)`：单点历史读
- `(*Store).SnapshotAt(namespace, rev) ([]KeyValue, error)`：整命名空间快照
- `(*Store).Rollback(ctx, targetRev) (newRev, error)`：全库原子回滚
- `(*Store).CurrentRevision() (uint64, error)`、`Namespaces()`、`Stats()`
- `(*Store).Close() error`：flush WAL 并释放文件锁

### 持久化模式（Option）

- 默认：每次提交单独 `fsync`，最强持久性，吞吐受磁盘 fsync 延迟限制；
- `WithoutSync()`：不逐次 fsync，进程被 SIGKILL 仍原子一致，仅整机断电可能丢
  内核页缓存中最后若干提交；
- `WithGroupCommit(d)`：后台线程按时间窗口（默认 200µs）聚合多个提交共享一次
  `fsync`，保留逐提交崩溃原子性，同时大幅提升并发耐久性写吞吐。

## 性能

在 13th Gen Intel i7-1360P、`GOMAXPROCS=1`（单核）下多轮采样的实测区间：

| 基准 | 单核吞吐 | 备注 |
| --- | --- | --- |
| `BenchmarkReadGet` | 1000 万–2200 万 ops/s | 版本链不可变读，2 次小分配 |
| `BenchmarkWriteNoSync` | 95 万–190 万 ops/s | 单条原子提交，已超 70 万目标 |
| `BenchmarkBatchCommitNoSync` | 100 万–200 万 entry/s | 32 条/批，按 entry 计 |
| `BenchmarkMixed` | 数十万 ops/s | 读写并发竞争同一把提交锁 |

复现命令：

```sh
GOMAXPROCS=1 go test ./cfgsnap/ -run '^$' -bench . -benchmem
go test ./cfgsnap/ -race ./...      # 竞态检测
go test ./cfgsnap/ -count=1         # 含真实 SIGKILL 子进程恢复测试
```

说明：默认 `fsync` 模式的单条提交吞吐由物理磁盘 fsync 延迟决定（本机 ext4
约 1.5–6.6ms/次，即约 150–600 次/秒），这是持久性的物理上限而非算法瓶颈；
需要耐久性与高吞吐兼得时使用 `WithGroupCommit`，或在 SSD/NVMe 上获得数量级
提升。无 fsync 路径与读路径在单核上稳定超过 70 万 ops/s。

## 测试覆盖

- 提交/快照/删除/空值/返回值防别名；
- 重启全量重放、revision 单调续号、历史快照可读；
- 人为撕裂 WAL 尾巴的截断恢复、已封分段损坏拒绝打开；
- 回滚（含跨命名空间增删改）后重启一致性、反复来回回滚的版本链完整性；
- 8 写 4 读并发的 revision 唯一性/无空洞、批次原子性、文件锁排他；
- 真实子进程 `SIGKILL` 期间持续提交 / 回滚被杀死后的状态一致性；
- 组提交的并发唯一性、关闭排空与重启完整性。
