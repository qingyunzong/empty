可观测性数据采集管道（参考 Vector / FluentBit Disk Buffer V2 架构）在面对下游网络抖动或写入限流时，需要把海量事件安全暂存到本地有界磁盘环形队列中：写入端将带单调 `record_id` 与 CRC32C 校验的变长记录顺序追加到定长上限的分段数据文件（Data File，如 `buffer-data-0.dat`、`buffer-data-1.dat`），消费端批量读取并发送到下游，但**只有收到下游对某批次 `record_id` 集合的显式确认（Ack）**后，才推进持久化双槽位账本文件（Ledger）中的 `reader_file_id` 与 `reader_record_id` 并物理删除已完全确认的旧分段文件；若缓冲区总字节数达到 `max_size`，依据配置执行 `BLOCK`（阻塞上游背压）或 `DROP_NEWEST`（丢弃新事件并精确计数）。请为日志与指标采集代理实现一套可导入的 Go 分段磁盘缓冲与背压确认包（纯标准库实现）。必须实现：1）双页原子切换的持久化 `Ledger` 元数据与顺序分段数据文件格式（含记录头长度、单调 `record_id`、CRC32C 及段尾截断标记）；2）支持消费端**乱序确认（Out-of-Order Ack）**的连续水位线推进器：允许多个下游并发批次在途，维护已读未确认区间与离散已确认集合，仅当最低未确认空洞被填补时才推进持久化 `acked_watermark` 并在整段文件全部确认后立即 `unlink` 释放磁盘配额；3）实现崩溃恢复重放逻辑：重启时从 `Ledger` 定位当前读写段，自动跳过并截断尾部半写/CRC 损坏记录，精准重投所有“已落盘但未 Ack”的事件且绝不重复投递已 Ack 事件。测试须覆盖跨多段文件滚动与自动删除、乱序批次 Ack 水位推进、满容 `BLOCK` 背压解除、以及模拟写入中途截断损坏后的崩溃恢复零丢失。

## 实现说明

根目录包名为 `diskbuffer`，仅使用 Go 标准库。关键文件：

- `format.go`：32 字节记录头、`HeaderLength`、单调 `record_id`、CRC32C（Castagnoli）、变长 payload 与段尾 `DBRT` 标记。
- `ledger.go`：`buffer-ledger-0.ledger` / `buffer-ledger-1.ledger` 双页快照；临时文件 fsync 后原子 rename，读取时选择序列号最新且 CRC 有效的页面。
- `ack.go`：已读未确认区间、离散 Ack 区间、连续水位线推进与区间压缩。
- `buffer.go`：`Open`、`Append`/`AppendContext`、`ReadBatch`、`Ack`/`AckIDs`、容量背压、分段回收与 `Close`。
- `recovery.go`：启动扫描、尾部半写/CRC 损坏截断和恢复统计。
- `diskbuffer_test.go`、`ack_test.go`、`format_test.go`、`ledger_internal_test.go`：需求场景与格式/账本单元测试。

## 快速使用

```go
import diskbuffer "prescreen.local/ps-dc87c98bc9"

cfg := diskbuffer.DefaultConfig("/var/lib/observability/buffer")
cfg.MaxSize = 1 << 30
cfg.MaxSegmentBytes = 64 << 20
cfg.Behavior = diskbuffer.Block // 或 diskbuffer.DropNewest

buf, err := diskbuffer.Open(cfg)
if err != nil {
    panic(err)
}
defer buf.Close()

recordID, err := buf.Append(eventPayload)
if errors.Is(err, diskbuffer.ErrBufferFull) {
    dropped := buf.Stats().DroppedRecords
    _ = dropped
}

batch, err := buf.ReadBatch(ctx, 256, 1<<20)
if err != nil {
    return err
}
if err := sendToDownstream(batch.Records); err == nil {
    _ = buf.Ack(batch) // 也可调用 buf.AckIDs(batch.IDs...)，支持乱序 Ack
}
```

`DROP_NEWEST` 下，满容追加会返回包装了 `diskbuffer.ErrBufferFull` 的错误，并通过 `Stats().DroppedRecords`、`DroppedPayloadBytes`、`DroppedDiskBytes` 精确计数。`BLOCK` 下追加会在条件变量上等待；完全确认的滚动分段被 unlink、配额释放后自动唤醒。

## 测试

```bash
go test ./... -count=1
go test ./... -race -count=1
```
