# traceclock

`traceclock` 是一个纯 Go 标准库实现的分布式 Span 时钟偏移检测与最小扰动因果修正包，可直接嵌入 Jaeger/Zipkin 的追踪查询后端。

它接收来自不同宿主机、可能乱序的 Span，重建 `ChildOf` / `FollowsFrom` DAG，估计每台主机的相对时钟偏移，输出修正后的时间与逐 Span 审计明细。

## 快速开始

```go
result := traceclock.CorrectTrace(traceclock.Trace{
    ID:    "trace-1",
    Spans: spans,
    RPCs:  rpcs, // 可选；跨主机同步 ChildOf 也会自动推导 RPC 观测
})

hostB := result.HostOffsets["host-b"]
_ = hostB

for _, correction := range result.Corrections {
    fmt.Println(
        correction.SpanID,
        correction.OriginalStart,
        correction.CorrectedStart,
        correction.ClockOffset,
        correction.TotalStartOffset,
    )
}

for _, jump := range result.ClockJumps {
    fmt.Println("clock jump:", jump.Hosts, jump.LowerBound, jump.UpperBound)
}
```

主要公共 API：

- `CorrectTrace(trace, ...Options) Result`：完整重建、偏移估计与因果修正。
- `Correct(spans, rpcs) Result` / `CorrectWithOptions(...)`：便捷入口。
- `BuildCausalGraph(spans)` / `BuildGraph(spans)`：只构建容错 DAG。
- `Result.HostOffsets`、`Result.Corrections`、`Result.RPCs`、`Result.ClockJumps`、`Result.Anomalies`。

`Options` 的零值即默认行为；可关闭 RPC 推断、关闭因果修正或调整 Clock Jump 判定容忍度。

## 数据模型

每个 `Span` 的 `Start` / `End` 必须来自其 `Host` 的本地时钟。`ParentID` 等价于一个同步 `ChildOf`；多个父节点通过 `References` 表达。

显式 RPC 使用四个规范时间戳：

```text
CS  客户端发出请求
CR  客户端收到响应
SR  服务端收到请求
SS  服务端发出响应
```

客户端/服务端同 Span 模型用 `ClientSpanID == ServerSpanID` 表示，不会产生重复 Span 或父子图边；父子双 Span 模型用两个不同 ID 表示。

## 偏移估计

本包使用统一约定：

```text
corrected = observed + offset
```

因此“时钟快 20ms”的主机偏移为 `-20ms`。

对一次跨主机同步 RPC，服务端相对客户端的修正量 `d` 必须满足：

```text
CS - SR <= d <= CR - SS
```

对称网络延迟下的中点为：

```text
d = ((CS + CR) - (SR + SS)) / 2
```

同一主机对的多个调用先做区间交集；交集非空时取交集中点，交集为空时取各观测中点的最小二乘均值，并输出 `ClockJump`。跨主机主机图的连通分量以根 Span 所在主机为基准，通过全局法方程同时求解所有主机偏移，因此多跳正负偏移级联不会逐级累积误差。

## 因果修正

- 同步 `ChildOf`：修正后要求子 Span 完整落于父 Span 区间内。若主机偏移仍不足以满足，则优先保持子 Span 时长并做最小整体平移；若子 Span 时长大到物理上无法包含，则裁到父区间并记录审计明细。
- 异步 `FollowsFrom`：只要求 `child.start >= parent.start`，绝不因父 Span 结束而截断子 Span。
- 自引用、悬空父节点、跨 Trace 引用、重复 Span ID、环路回边均为非致命异常，处理结果写入 `Result.Anomalies` 与 `Result.Graph.IgnoredEdges`。

## 验证

测试覆盖正负多跳级联偏移还原、同主机多次调用一致修正、矛盾观测的 Clock Jump、异步不截断、共享 Span/双 Span RPC 模型、环路/孤儿/自环容错以及跨 Trace 引用隔离。

```bash
go test ./...
go vet ./...
```
