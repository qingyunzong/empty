# Stick-Table 存储与 Peers 多节点增量同步聚合引擎

高可用四/七层负载均衡集群（HAProxy Peers 架构）为了在多台边缘代理之间共享全局粘性会话表、并发连接数与滑动窗口速率统计（Stick-Table），采用基于有序更新 ID（update_id）的异步增量 Peers 协议同步各节点的表项变更。本仓库用 Go 标准库实现了可嵌入边缘代理控制面的 Stick-Table 存储与 Peers 多节点增量同步聚合引擎包。

## 包结构

纯 Go 标准库实现，分为两个包：

- `sticktable`：有界 LRU 存储引擎与指标列
- `peers`：Peers 增量同步状态机与可插拔传输

## sticktable

- 键类型：IPv4 / IPv6 / 字符串（`ParseKey`、`IPKey`、`StringKey`），规范文本作为内部主键。
- 指标列（每个来源节点一个 `Shard`）：
  - `gpc0` 通用计数器、`conn_cur` 当前连接数（按来源分片求和）。
  - `http_req_rate(period)` 双周期加权滑动频率计，移植 HAProxy `freq_ctr`：
    `rate = (Past*(1-pos) + Curr) * 1000 / periodMs`，`pos` 为当前周期已过比例；
    跨周期时旧窗口线性衰减，避免边界速率跳变。
  - `ServerID` 覆盖型属性，按时间戳 LWW 决胜，时间戳相同则按 NodeID 确定性决胜。
  - TTL 截止时间，后台 ticker 与手动 `Sweep` 惰性淘汰；成功读取刷新 LRU 位置。
- 容量满时从 LRU 尾部驱逐并回调 `OnEvict`，由同步引擎复制删除事件。
- CRDT 合并：`MergeShard` 以 `Shard.Version` 保证同来源幂等、乱序投递安全；跨来源
  分片只在读时聚合，后到更新不会覆盖先到的其他节点计数/速率。

## peers

- 每次本地写入追加一条带单调 `local_id` 的 `Record` 到有界有序更新日志（`update_log`）。
- 每个 Peer 维护 `pushed_id / acked_id` 水位：增量批次按水位发送，收到 `Ack` 后推进，
  并按所有在线非教学 Peer 的最低水位裁剪日志。
- 新节点或日志窗口已被裁剪的重连节点进入 `teaching`：发送 `Begin` + 全量快照分页
  `Update` + `End`，对端按教学来源清理陈旧分片后回教学 Ack，随后从 `baseline_id+1`
  增量追平；普通断线重连直接从首个未确认 ID 断点续传，不触发全量补发。
- `Transport` 为接口；内置进程内全互联 `Mesh`（保序、可切断/恢复链路模拟分区），
  可替换为 TCP 等保序传输实现。

## 嵌入示例

```go
mesh := peers.NewMesh()
engine, _ := peers.NewEngine(peers.EngineConfig{
    NodeID:      "edge-1",
    Capacity:    100_000,
    RatePeriods: []time.Duration{10 * time.Second, time.Minute},
    Transport:   mesh,
})
engine.Start()
defer engine.Close()

mesh.Register(engine)                 // 注册到内存传输
mesh.Connect("edge-1", "edge-2")
_ = engine.AddPeer("edge-2", false)   // false=增量，true=全量 teaching

key, _ := sticktable.ParseKey("203.0.113.7")
_ = engine.ObserveHTTP(key)           // 自动排队 local_id 并异步同步
view := engine.Table().Get(key)       // 全局聚合视图
```

## 测试

```
go test -race ./...
```

- `TestFreqCtrInterpolation`：双周期插值精度（周期内/跨边界/双周期后归零）。
- `TestReconnectResumesFromAckWatermark`：断线期间写入，重连后增量断点续传且不重教。
- `TestLRUEvictionReplicates`：容量满 LRU 驱逐事件复制到对端并收敛。
- `TestMultiNodeAggregatedRate` / `TestConcurrentWritesAggregate`：多节点与并发
  写同一键，按来源分片累加得到准确全局速率/计数（`-race` 验证）。
- `TestNewNodeTeachingSnapshot`、`TestForcedReTeachingWhenLogPruned`：全量补发与
  日志掉队后强制 re-teach。
