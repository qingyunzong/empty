流式消息队列的 `Key_Shared` 订阅（参考 Pulsar）允许单分区多消费者并发消费，同时强制同 Key 严格保序且不被双消费者并发处理。其难点在于：消费者扩缩容触发 `0..65535` 哈希槽区间重划时，若新消费者立刻拉取新分到的 Key 而旧消费者尚有同 Key 在途未确认消息，就会破坏顺序，须借 `RecentlyJoinedConsumers` 屏障暂缓派发；同时多消费者乱序单条确认（Individual Ack）产生离散空洞（Ack Holes），仅当最低连续空洞填补后才推进 `MarkDeletePosition`。为流消息 Broker 实现纯 Go 标准库可导入 `Key_Shared` 分发与游标包。需包含：1）Sticky Hash Range 路由器：将 `0..65535` 哈希空间按一致性哈希环切分为互不重叠闭区间 `[start, end]`，支持消费者热增删最小迁移；2）乱序 Ack 压缩区间集合与 `MarkDeletePosition` 推进器：合并相邻已确认位置，追踪每条在途消息 `(entryId, keyHash, consumerId)`，断连时仅重投该消费者未确认空洞并优先派给新属主；3）`RecentlyJoinedConsumers` 保序屏障：新消费者加入时记录最大已派发位置 `joinPosition`，对落在其新区间且晚于 `joinPosition` 的消息，若存在更早同 Key 未确认在途消息则阻塞派发，待前置确认或重投后自动放行。以扩缩容同 Key 保序、乱序 Ack 合并及断连局部重投测试验证。

## 实现

纯 Go 标准库，可导入包 `prescreen.local/ps-51dcac7734/keyshared`：

- `keyshared/hashrange.go` — `StickyHashRangeRouter`：一致性哈希环将 `0..65535` 切分为互不重叠闭区间 `[start, end]`，消费者热增删仅迁移相邻区间。
- `keyshared/tracker.go` — `AckTracker`：乱序 Individual Ack 压缩为不相交区间集合，最低连续空洞填补后推进 `MarkDeletePosition`；按 `(entryId, keyHash, consumerId)` 索引在途消息，断连时仅返回该消费者未确认空洞。
- `keyshared/barrier.go` — `Barrier`：`RecentlyJoinedConsumers` 保序屏障，按 `joinPosition` 拦截存在更早同 Key 跨消费者在途消息的派发。
- `keyshared/dispatcher.go` — `Dispatcher`：三者组装的分发器；断连重投按 entryId 顺序派给新属主，前置确认或重投后自动放行被屏障阻塞的消息。

```go
d := keyshared.NewDispatcher(100, func(consumerID string, m keyshared.Message) {
    send(consumerID, m)
})
d.AddConsumer("c1")
consumer, ok := d.Dispatch(keyshared.Message{EntryID: 1, Key: "order-42"})
_ = d.Ack(consumer, 1)
```

验证：`go test ./...`（扩缩容同 Key 保序、乱序 Ack 合并与游标推进、断连局部重投）。
