# eventfabric

基于 Go 标准库实现的可嵌入事件一致性基础设施，包含两个可独立使用的包：

- `outbox`：Transactional Outbox 幂等中继、多实例租约抢占、聚合根内严格保序、指数退避重试与死信队列。
- `projector`：向量时钟与显式因果依赖驱动的投影缓冲区、有界乱序暂存、Gap Fill 请求、`(StreamID, EventSeq)` 压缩位图/水位去重和检查点恢复。

模块仅使用 Go 标准库，`go.mod` 声明 Go 1.22。

## 包结构

- `outbox/types.go`：事件、记录、状态、`Store` 与 `Publisher` 接口。
- `outbox/memory_store.go`：并发安全的内存 Store，可直接用于测试和单机开发。
- `outbox/relay.go`：租约领取、续期、发布、失败退避、CAS 完成和轮询循环。
- `outbox/backoff.go`：确定性指数退避策略。
- `projector/clock.go`：向量时钟比较、合并与规范化。
- `projector/dedup.go`：水位 + 稀疏 64 位压缩位图去重索引。
- `projector/order.go`：因果优先、坐标决胜的确定性事件排序。
- `projector/projector.go`：因果就绪判断、有界缓冲、投影回调和 Gap 请求。
- `projector/checkpoint.go`：检查点模型、内存 Store 和原子文件 Store。
- `*_test.go`：覆盖租约防双发、保序重试、DLQ、因果补拉、冲突决胜、位图和重启恢复。

## Outbox 状态机

记录状态为：

```text
PENDING -> CLAIMED -> PUBLISHED
                  \-> DEAD_LETTER

失败但未超限：CLAIMED -> PENDING（携带 NextRetryAt，等待退避后再次 Claim）
```

`MemoryStore.ClaimDue` 在一个临界区内完成：

- 只领取到期的 `PENDING`，或租约已过期的 `CLAIMED`。
- 每个 `AggregateID` 只选择当前最早可领取的序列头。
- 同一聚合根中若存在更小序号且未达到 `PUBLISHED` 的记录，则后续序号不会被领取。
- 租约接管时递增 `Revision` 并更换 `LeaseToken`；`Succeed`、`Fail` 和 `RenewLease` 都校验乐观版本与令牌。
- 发布失败按 `BackoffPolicy` 计算 `NextRetryAt`；总尝试次数达到 `MaxAttempts` 后转入 `DEAD_LETTER`。
- 某个聚合根进入 DLQ 后只会保持该聚合根的顺序屏障，其他聚合根继续被领取和发布。

生产环境可实现 `outbox.Store`，将领取落到与业务写同一个事务的数据库中，例如使用行锁、`SKIP LOCKED`、聚合序列头查询和版本号 CAS。

## Projector 因果交付

每条事件包含：

```go
projector.Event{
    StreamID: "order",
    Seq:      12,
    Clock:    projector.VectorClock{"order": 12, "payment": 3},
    Dependencies: []projector.Ref{
        {StreamID: "payment", Seq: 3},
    },
}
```

投影器维护已应用向量时钟和去重索引。事件就绪条件为：

1. 所有显式 `Dependencies` 均已应用。
2. 事件向量时钟中除自身坐标外的所有坐标均不高于已应用时钟前沿。
3. `(StreamID, EventSeq)` 未被水位或稀疏位图命中。

多个就绪事件按以下规则获得确定性顺序：

- 向量时钟存在 happens-before 关系时，因果在前的事件先执行。
- 并发或时钟相等时，按 `(StreamID, EventSeq, ID)` 字典序决胜。

未就绪事件进入容量为 `BufferCapacity` 的有界暂存区；超过 `OutOfOrderWindow` 且仍缺前置时，`CheckGaps` 生成带冷却的 `GapRequest`，可通过 `GapHandler` 回调上游补拉。缺口事件经 `Ingest` 进入后，投影器会在同一次 drain 中按拓扑序解锁后续事件。

## 幂等与检查点

`DedupIndex` 对连续序列使用 `Watermark` 快路径，对水位之上的乱序已应用序列使用稀疏 64 位位图。检查点同时序列化去重状态和 `AppliedClock`。

文件检查点使用临时文件、`fsync` 和原子 `rename`：

```go
checkpointStore, err := projector.NewFileCheckpointStore("./data/projector-checkpoint.json")
if err != nil {
    panic(err)
}

engine := projector.New(projector.Config{
    BufferCapacity:   1024,
    OutOfOrderWindow: 2 * time.Second,
    GapCooldown:      time.Second,
    CheckpointStore:  checkpointStore,
    GapHandler: func(ctx context.Context, request projector.GapRequest) error {
        return fetchAndIngestMissingRefs(ctx, request.MissingRefs)
    },
}, func(ctx context.Context, event projector.Event) error {
    return materializedView.Apply(ctx, event)
})

if err := engine.Restore(ctx); err != nil {
    return err
}

// Replay the event log from the durable source. Committed coordinates are
// rejected with projector.ErrDuplicate; events after the checkpoint are applied.
for _, event := range eventLog {
    if err := engine.Ingest(ctx, event); err != nil && !errors.Is(err, projector.ErrDuplicate) {
        return err
    }
}
```

投影回调应保持幂等，或使用事件 ID/坐标做视图侧去重；这是因为“回调已成功但检查点尚未落盘”的崩溃窗口中，未提交事件会在恢复后重放。

## 快速使用 Outbox Relay

```go
store := outbox.NewMemoryStore()
if err := store.Append(ctx, outbox.Event{
    ID:          "order-created-1",
    AggregateID: "order:42",
    Seq:         1,
    Type:        "OrderCreated",
    Payload:     payload,
}); err != nil {
    return err
}

relay, err := outbox.NewRelay(store, outbox.PublisherFunc(func(ctx context.Context, record *outbox.Record) error {
    return messageBroker.Publish(ctx, record.ID, record.Payload)
}), outbox.Config{
    Owner:              "instance-1",
    LeaseTTL:           10 * time.Second,
    PollInterval:       100 * time.Millisecond,
    ClaimLimit:         32,
    MaxAttempts:        5,
    Backoff:            outbox.ExponentialBackoff{Base: 200 * time.Millisecond, Factor: 2, Max: 30 * time.Second},
    LeaseRenewInterval: 3 * time.Second,
})
if err != nil {
    return err
}

go relay.Run(ctx)
```

下游投递应使用 `Record.ID` 或 `(AggregateID, Seq)` 作为幂等键；租约令牌和乐观版本用于中继状态防双提交，下游仍需按至少一次投递语义去重。

## 测试

```bash
gofmt -w .
go test ./... -count=1
go test -race ./... -count=1
```

关键测试：

- `outbox/relay_test.go`：多实例并发领取仅发布一次、租约过期接管与旧版本完成失败。
- `outbox/relay_test.go`：同聚合严格顺序、两次失败后的指数退避时间和到期重试。
- `outbox/relay_test.go`：毒事件进入 DLQ、不阻塞健康聚合，以及 DLQ 重放后恢复顺序。
- `projector/projector_test.go`：并发向量时钟事件的确定性顺序和决胜。
- `projector/projector_test.go`：乱序暂存、窗口内不请求、超时 Gap Fill、补拉后解锁。
- `projector/projector_test.go`：水位/位图去重、检查点导出导入和崩溃后未提交事件重放。
- `integration_test.go`：Outbox Relay 到 Projector 的端到端衔接与每流序号检查。
