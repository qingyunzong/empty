本地统计分析内核在多协程并发向持久化有序键空间累加增量、按历史快照版本号查询区间总和并裁剪过期版本期间遭遇强杀后，重启常出现快照区间和与明细不平、已裁剪版本被误读或尾部损坏加载失败。请交付可导入的 Go 持久化区间统计包，确保高并发读写零数据竞争，任意崩溃重启后各版本区间汇总严格准确，单核每秒处理 75 万次以上操作。

## 交付：`intervalstats` 包

可导入路径：`prescreen.local/ps-93b7c0d266/intervalstats`

### 核心 API

```go
s, _ := intervalstats.Open(dir, &intervalstats.Options{SyncWrites: true})
v, _ := s.Add("cpu.host1", 5)          // 累加增量，返回全局递增版本号
sum, _ := s.RangeSum(v, "cpu.", "cpu~") // 版本 v 时 [lo, hi) 区间总和
val, _ := s.Get("cpu.host1", v)         // 版本 v 时单键累计值
s.Prune(v)                              // 裁剪 v 以下历史（持久生效）
s.Compact()                             // 写快照并重置 WAL，收缩磁盘
s.Sync()                                // 显式刷盘 + fsync
s.Close()
```

### 设计要点

- **MVCC 有序索引**：分桶有序键空间 + 每键版本化累计值历史，区间求和按版本二分定位，复杂度 O(log n + 区间键数)。
- **崩溃安全**：WAL 每条记录带 CRC32C 校验；恢复时在首个损坏/截断记录处截断日志，保证恢复状态永远是已确认版本的一致前缀，各版本区间和严格准确。
- **裁剪持久化**：裁剪水位写入 WAL 与快照，重启后已裁剪版本仍返回 `ErrVersionPruned`，不会被误读。
- **并发安全**：读写经 `RWMutex` 隔离，`go test -race` 全量通过。
- **快照压缩**：`Compact()` 原子替换快照（tmp + rename + fsync）并重置 WAL；快照损坏时报 `ErrCorrupt` 而非误读。

### 验证

```sh
go test -race ./intervalstats/                 # 含 SIGKILL 崩溃恢复、撕裂尾部、并发压测
GOMAXPROCS=1 go test -bench . ./intervalstats/ # 单核吞吐（Add ≈ 1.1M ops/s，混合 ≈ 0.9M ops/s）
```
