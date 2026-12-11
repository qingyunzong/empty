# delayidx

`delayidx` 是一个可导入的 Go 持久化延迟消息索引：分层哈希时间轮负责高吞吐调度与取消，
mmap WAL、原子快照和 CRC32C 负责崩溃恢复。

```go
import "prescreen.local/ps-a286c284dc"
```

## 快速开始

```go
ix, err := delayidx.Open("/var/lib/myapp/delay")
if err != nil {
    log.Fatal(err)
}
defer ix.Close()

// 投递：id 在 Ack/Cancel 之前唯一。
err = ix.Schedule("order-42", time.Now().Add(30*time.Second), payload)

// 取消尚未投递的消息。
ok, err := ix.Cancel("order-42")

// 推进时钟并取回到期消息。
due, err := ix.Advance(time.Now())
for _, d := range due {
    if err := consume(d); err != nil {
        continue // 不 Ack，崩溃恢复后会重新投递
    }
    if _, err := ix.Ack(d.ID); err != nil {
        log.Print(err)
    }
}
```

`AckDeliveries` 可以一次确认一批 `Delivery`，并校验每个消息的 `Sequence`，因此旧投递
不会误确认后来复用同一 id 的新消息：

```go
n, err := ix.AckDeliveries(due)
```

## API

| API | 说明 |
| --- | --- |
| `Open(dir, opts...)` | 打开或创建索引；同一目录默认加进程锁 |
| `Schedule(id, due, payload)` | 绝对时间投递 |
| `ScheduleAfter(id, delay, payload)` | 相对当前时钟投递 |
| `ScheduleUnixNano(id, due, payload)` | Unix 纳秒绝对时间投递 |
| `Cancel(id)` | 取消待投递消息，返回是否取消成功 |
| `Advance(now)` / `AdvanceUnixNano` / `AdvanceUnixMilli` | 推进时钟并返回到期消息 |
| `Ack(ids...)` / `AckDelivery` / `AckDeliveries` | 批量/单个确认，写入单条 WAL 记录 |
| `Pending()` / `Len()` / `Stats()` | 状态统计 |
| `Sync()` | 主动 msync |
| `Compact()` | 生成新快照并切换 WAL 代际 |
| `Close()` | 刷盘、关闭文件、释放目录锁 |

常用选项：

```go
delayidx.Open(dir,
    delayidx.WithTick(time.Millisecond),
    delayidx.WithSyncMode(delayidx.SyncOS),
    delayidx.WithWALSize(64<<20, 1<<30),
    delayidx.WithMaxRecordSize(16<<20),
)
```

## 崩溃语义

- `Schedule`、`Cancel`、`Ack` 在全局线性化写锁内完成；并发调用无数据竞争。
- 每个变更先写入 mmap WAL，再更新内存时间轮和索引。
- `Cancel` / `Ack` 返回后，对应记录已经写入 WAL；恢复时按 LSN 顺序重放。
- 取消记录带目标版本号，只作用于当时那次投递，不会误删之后复用同一 id 的新消息。
- `Advance` 只返回到期消息，不隐式确认。崩溃发生在 `Ack` 之前时，未确认消息会重新投递；
  这是持久队列的 at-least-once 语义。已确认消息不会再次出现。
- 时间轮按 tick 定位槽位，但返回前会用精确纳秒截止时间校验，消息不会被提前投递。
- 日志记录包含长度和 CRC32C。恢复时从 WAL 头部顺序扫描，遇到不完整、长度异常或校验失败
  的记录立即停止，并把有效前缀作为恢复点；损坏尾部不会阻断启动。
- 快照通过临时文件 + `fsync` + 原子 `rename` 提交，manifest 最后提交。崩溃只会留下旧代际
  或新代际，不会留下两者混合的半状态。

### 断电持久性

- `SyncOS`（默认）：记录已进入操作系统页缓存，可抵御进程崩溃、panic、`SIGKILL`，吞吐最高。
- `SyncInterval`：后台定期 `msync`，在吞吐和掉电窗口之间折中。
- `SyncAlways`：每次变更后 `msync`，用于要求掉电后已返回操作不丢失的场景；吞吐受磁盘
  fsync 限制。也可以在关键检查点手动调用 `Sync()`。

## 文件布局

```text
dir/
  CURRENT                     原子提交的 manifest
  snapshot-<gen>.pdx          全量待触发集合 + 最后 LSN + tick
  wal-<gen>.pdx               带 CRC32C 的顺序操作日志（mmap）
  LOCK                        flock 进程锁
```

恢复时优先使用 `CURRENT` 指向的代际；manifest 损坏时扫描所有代际，选择 LSN 最大的有效
快照 + WAL 组合。旧代际保留一代用于回退，更老的代际在压缩后清理。

## 性能

单核、每条消息恰好一次 `Schedule` + 一次 `Cancel`，WAL 使用 `SyncOS`：

```text
BenchmarkScheduleCancelSingleCore-16  599.5 ns/op  4152964 schedule+cancel/s
```

不同机器和负载会有波动；本项目验收门槛为单核 700,000 次/秒。

复现：

```bash
go test -run '^$' -bench BenchmarkScheduleCancelSingleCore -benchtime=2s
```

测试与校验：

```bash
go test ./...
go test -race ./...
```

时间轮参数为 5 层 × 256 槽。默认 1ms tick 的可调度范围约为 34.8 年；更小的 `Tick`
会按比例缩短可调度跨度并增大每秒 tick 数。`ErrTooFar` 表示截止时间超出该范围。

## 约束

- 一个目录同时只允许一个 `Index` 写入；需要多进程共享时应在外部做分片。
- 同一个 id 在 `Ack`/`Cancel` 前不能重复投递；重复投递返回 `ErrDuplicate`。
- 调用方在 `Schedule*` 返回前不得并发修改传入的 payload。
- `Tick` 会写入快照。重新打开时使用快照中的 tick，避免旧的截止时间被错误解释。
