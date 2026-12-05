# boundedhash

Go 标准库实现的有界负载一致性哈希与故障域多副本路由包，可直接嵌入七层代理、缓存路由层或无状态网关。模块路径为 `prescreen.local/ps-517575c0b0`，包名 `boundedhash`。

## 能力

- 加权虚拟节点环：每个物理节点按 `Weight * VirtualNodesPerWeight` 生成稳定环 token，使用 SHA-256 前 8 字节作为 64 位环位置，避免结构化键/虚拟节点名在弱雪崩哈希下聚集。
- 有界负载溢出：路由键时先取顺时针首个虚拟节点；物理节点达到容量后继续沿环跳过，直到找到可接纳节点。容量按
  `cap_i = ceil(c * total_load * w_i / sum(w))`
  精确有理数计算，默认 `c=1.25`。
- In-Flight 追踪：`Route` 成功后原子预留一个负载槽，`Lease.Release` 释放节点与集群总负载；重复释放安全。
- 动态拓扑：`AddNode`、`RemoveNode`、`DrainNode`、`UndrainNode` 原子切换不可变环快照；旧环上的在途租约仍可正常释放。
- 多副本故障域：`RouteReplicas` 选取互不相同的物理节点，并支持 `zone`、`rack` 或同时约束；故障域不足时返回 `ErrInsufficientFaultDomains`，或通过 `WithDegradeOnDomainShortage` 显式返回标记为 `Degraded` 的最佳努力副本集。
- 迁移监控：`CompareRings` / `Router.MigrationReport` / `Router.PreviewMigration` 对给定键集合精确计算迁移键数和比例。
- 热点探测：`Router.HotKeys` 与 `Router.TopKeys` 基于每键在途计数和累计请求数输出热点。
- 并发模型：环快照通过 `atomic.Pointer[Ring]` 无锁读取；节点负载使用 `atomic.Int64`；单次扫描与容量提交在极短 `admitMu` 临界区内线性化，避免并发检查-提交竞态。

## 快速使用

```go
import (
    "errors"
    "fmt"

    boundedhash "prescreen.local/ps-517575c0b0"
)

nodes := []boundedhash.NodeConfig{
    {ID: "cache-1", Zone: "az-a", Rack: "rack-a1", Weight: 1},
    {ID: "cache-2", Zone: "az-a", Rack: "rack-a2", Weight: 2},
    {ID: "cache-3", Zone: "az-b", Rack: "rack-b1", Weight: 1},
}

router, err := boundedhash.NewRouterWithNodes(nodes,
    boundedhash.WithLoadFactor(1.25),
    boundedhash.WithVirtualNodesPerWeight(128),
)
if err != nil {
    panic(err)
}

// 单副本路由；请求结束必须释放。
lease, err := router.Route("hot-cache-key")
if err != nil {
    // 可返回 503、重试或切换到降级路由。
    panic(err)
}
defer lease.Release()

// 写入 3 个副本，要求 zone 和 rack 均互不相同；域不足时显式降级。
set, err := router.RouteReplicas("write-key", 3,
    boundedhash.WithFaultDomainIsolation(),
    boundedhash.WithDegradeOnDomainShortage(),
)
if err != nil {
    if errors.Is(err, boundedhash.ErrInsufficientFaultDomains) {
        // 按业务策略报错或使用备用拓扑。
    }
    panic(err)
}
defer set.Release()

// 平滑排水：不再接纳新请求，已有租约继续执行并释放。
_ = router.DrainNode("cache-1")

// 扩容迁移率评估。
before := router.RingSnapshot()
keys := make([]string, 100000)
for i := range keys {
    keys[i] = fmt.Sprintf("cache-key-%06d", i)
}
_, _ = router.AddNode(boundedhash.NodeConfig{
    ID: "cache-4", Zone: "az-c", Rack: "rack-c1", Weight: 1,
})
report := router.MigrationReport(keys, before)
_ = report.MigrationRatio

hot := router.HotKeys(10, 20)
_ = hot
```

## 容量语义

`Router.Capacity(id)` 使用当前集群总活跃负载计算公式值。路由提交时，请求本身会成为新的一个活跃负载单位，因此提交校验使用投影总负载 `L+1` 和投影节点负载 `load_i+1`，保证成功提交后该节点满足对应总负载下的容量上界。已接纳请求不会因后续其他请求释放导致容量公式下调而被抢占；排水/缩容节点上的在途租约正常释放。

## 测试与基准

```bash
go test ./... -count=1
go test -race ./... -count=3
go test ./... -bench=BenchmarkRouteParallel -benchtime=1s
```

测试覆盖：

- 单键 100% 热点下 1600 个并发租约的硬容量边界、多节点溢出与热点指标。
- `c=1.05` 紧平衡因子下 8 个节点全部承接热点且分布比例有界。
- 15→16 扩容的实测迁移率约 `0.0641`，接近 `1/16=0.0625`；16 节点缩容迁移率约 `0.0703`。
- 200 个键的三副本跨 zone/rack 零冲突，以及 256 个并发副本集的域隔离。
- 故障域不足时严格报错和显式降级。
- Drain 节点不承接新请求但原有租约可释放。
- 16 路由 worker × 100 次与 120 轮动态增删并发下，最终总负载和节点负载均归零；`-race` 干净。

## 文件结构

- `config.go`：选项、节点配置与校验。
- `hash.go`：确定性环哈希。
- `ring.go`：加权虚拟节点环、二分顺时针定位与环快照。
- `capacity.go`：加权容量公式的精确有理数计算。
- `router.go`：Router、Lease、负载计数、容量提交、Stats。
- `replicas.go`：多副本选址与 zone/rack 故障域策略。
- `migration.go`：键集合迁移对比与预览。
- `metrics.go`：每键热点统计。
- `*_test.go`：验收测试与基准。
