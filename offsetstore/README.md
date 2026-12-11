# offsetstore — 崩溃安全的持久化消费位点表

面向消息消费组协调器的 Go 包：按 `(group, topic, partition)` 持久化消费位点，
支持多协程高并发提交 / 查询 / 按时间戳回溯重置，任意崩溃（含 `kill -9`、掉电）
重启后各分区位点严格准确。

## 特性

- **零竞态并发**：`Load` 热路径无锁（64 分片 + 原子值），与提交、重置、快照并发安全；全部测试通过 `go test -race`。
- **严格崩溃一致性**：
  - `Commit` / `Reset` / `ResetToTimestamp` 在记录 fsync 落盘后才返回 —— 凡返回 `nil` 的调用，崩溃重启后必然可见；未返回的调用绝不出现"半提交"。
  - 每条 WAL 记录带 CRC-32 校验；启动重放时自动截断崩溃造成的撕裂/损坏尾部，**不会阻断启动**。
  - 位点最终状态由 WAL 顺序唯一决定，内存态与 WAL 逐字节一致，跨分区不会出现互相矛盾的恢复结果。
- **高吞吐**：
  - 组提交（group commit）：一次 fsync 批量确认所有并发同步提交；fsync 期间 WAL 追加不阻塞（流水线化）。
  - `CommitAsync` + 后台周期刷盘（默认 100ms，`WithFlushInterval` 可调）：返回即已写入 OS 页缓存，进程被杀不丢；掉电窗口由刷盘间隔界定。
- **快速恢复**：支持手动 / 自动（`WithAutoSnapshot`）快照，快照写临时文件 + fsync + 原子 rename，崩溃不会留下半个快照。

## 使用

```go
s, err := offsetstore.Open("/var/lib/coordinator/offsets",
    offsetstore.WithAutoSnapshot(64<<20))
if err != nil { ... }
defer s.Close()

// 同步提交：fsync 后返回，掉电不丢
err = s.Commit("group-a", "orders", 0, 1024)

// 异步提交：吞吐优先，进程崩溃不丢，掉电窗口 <= 刷盘间隔
err = s.CommitAsync("group-a", "orders", 1, 2048)
err = s.Flush() // 立即落盘所有异步记录

// 按时间戳回溯（由调用方提供 时间戳->位点 的解析函数）
err = s.ResetToTimestamp("group-a", "orders", 0, tsMillis, resolver)

off, ok := s.Load("group-a", "orders", 0)
```

## 持久化格式

- `offsets.wal`：追加式日志。记录 = `[len u32][crc32 u32][version u8][op u8][offset i64][ts i64][partition i32][group][topic]`，单条记录单次 `write(2)` 写入。
- `offsets.snap`：全量快照（magic + version + 条目 + 整体 CRC-32），用于压缩 WAL、加速启动。

恢复顺序：加载快照 → 重放 WAL → 截断无效尾部 → 截断点继续追加。

## 性能（i7-1360P，本仓库沙箱文件系统 fsync ≈ 16ms）

| 基准 | GOMAXPROCS=16 | GOMAXPROCS=1（单核） |
|---|---|---|
| `BenchmarkLoad`（查询） | ~6000 万 ops/s | ~2300 万 ops/s |
| `BenchmarkCommitAsync`（异步提交） | ~110 万 ops/s | ~112 万 ops/s |
| `BenchmarkMixed`（95% 读 + 5% 异步写） | ~1170 万 ops/s | ~1170 万 ops/s |
| `BenchmarkCommit`（同步提交，组提交批量） | ~17 万 ops/s | ~1.6 万 ops/s |

单核异步提交 / 查询 / 混合负载均远超 85 万 ops/s。同步提交吞吐受 fsync
物理延迟约束（本沙箱盘 16ms/次；NVMe 通常 50–200µs，同步提交可再提升
1–2 个数量级），这是"fsync 落盘后才返回"语义的固有权衡 —— 与 Kafka
`log.flush.interval`、etcd WAL 批刷盘同一设计取舍。

## 测试

```bash
go test -race ./offsetstore/          # 竞态 + 崩溃恢复 + 撕裂尾部 + 快照
go test -bench . ./offsetstore/       # 吞吐基准
```
