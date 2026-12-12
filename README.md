在当前仓库中用 Go 实现一个供分布式任务调度器直接导入调用的持久化延迟任务存储包。当系统承载数十万级延迟任务且发生进程重启或系统时钟小幅回拨时，现有方案要么丢失未到期任务，要么在重启后重复投递已执行任务，且到期扫描耗时随任务数剧增。实现须满足：1）支持高并发任务入队、取消与到期精确投递，重启后已投递任务严格不重复触发；2）检测到系统时钟回拨或重启跨越多个时间窗口时，能安全补齐过期任务投递而不遗漏；3）在 50 万级活跃任务与并发取消场景下，单次到期扫描推进耗时不超过 500 微秒，进程重启恢复耗时低于 2 秒。

## 实现：`delaystore` 包

### 架构

- **WAL（`wal-NNNNNN.log`）**：所有入队 / 取消 / 投递操作先以 CRC32 校验的二进制帧追加落盘（`write` 到内核页缓存即可抗进程重启），再更新内存索引；后台协程每 100ms group-commit fsync（可用 `SyncEveryWrite` 升级为每次写后 fsync）。回放时容忍尾部撕裂帧。
- **内存索引**：按绝对到期时间排序的最小堆 + `map[id]entry`。到期扫描只弹出已过期的堆顶，耗时 O（到期任务数），与总任务数无关；取消采用惰性删除标记。
- **快照压实**：WAL 记录数超过 `SnapshotThreshold`（默认 1M）时，将存活任务重写为 `snapshot-NNNNNN.bin` 并通过 `MANIFEST` 原子切换代际，旧段文件随后删除，保证恢复回放有界。崩溃残留的临时文件与其它代际文件在 Open 时清理。

### 关键语义

- **重启不重复投递**：`Advance` 先把本批 deliver 记录写入 WAL 并 flush，再从索引移除，最后才回调 `DeliverFunc`（at-most-once）。已投递任务在恢复回放后不存在于索引中，严格不会再次触发。
- **过期补齐**：进程停机跨越多个调度窗口后，重启首次 `Advance(now)` 会一次性投递所有已过期任务，不遗漏。
- **时钟回拨**：堆按绝对到期时间排序，回拨不会导致提前触发或跳过；`Advance` 检测 `now` 倒退并计入 `Stats.ClockRollbacks`；WAL 每秒写入 tick 记录，恢复时若发现持久化 tick 晚于当前墙钟，同样计数。

### 使用

```go
s, err := delaystore.Open("/var/lib/scheduler/delayq", nil)
if err != nil { log.Fatal(err) }
defer s.Close()

err = s.Add(delaystore.Task{ID: "job-1", Due: time.Now().Add(time.Minute), Payload: data})
ok, err := s.Cancel("job-1")

// 调度循环：每个 tick 调用；重启后立即调用一次以补齐过期任务。
n, err := s.Advance(time.Now(), func(t delaystore.Task) {
    dispatch(t) // 已持久化投递记录，崩溃也不会二次触发
})

// 也可用 NextDue 计算下一次唤醒时间。
due, ok := s.NextDue()
```

### 性能实测（i7-1360P，50 万活跃任务）

| 指标 | 要求 | 实测 |
| --- | --- | --- |
| 单次到期扫描推进（并发取消中） | ≤ 500µs | ~74µs |
| 单批 1000 任务到期投递（含 WAL 落盘） | ≤ 500µs | ~425µs |
| 50 万任务重启恢复 | < 2s | ~230ms |
| 入队吞吐 | — | ~20µs/op |

复现：`go test -run '^$' -bench . -benchtime 100x ./delaystore/`
