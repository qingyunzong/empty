专为动态多跳网状网络与云边互联设计的距离矢量路由协议 **Babel（RFC 8966）** 彻底解决了传统 RIP 计数到无穷与短暂路由环路问题：每条路由由 `(Prefix, RouterID, SeqNo, Metric)` 标识，节点为每个 `(Prefix, RouterID)` 维护历史已接受最小距离表（Source Table，记录可行距离 `FD = (fs, fd)`）；只有当收到的路由通告满足**严格可行性条件（Feasibility Condition）**——即通告序列号严格更新（`seqno > fs`，按 16 位模回绕比较）或同序列号且通告度量严格更小（`seqno == fs && metric < fd`）——才允许被选为活跃路由，从而在数学上保证全网任意拓扑抖动期间**绝对无环（Loop-Free）**；当唯一可行路由失效陷入“饥饿（Starvation）”状态时，节点沿反向路径发送 `Seqno Request` 逐跳转发至源路由器请求递增序列号并广播新版通告解除饥饿。请为边缘动态路由控制面实现一套可导入的 Go Babel（RFC 8966）协议编解码、可行性校验与无环路由收敛包（仅使用 Go 标准库）。核心机制：1）严格按 RFC 8966 大端格式编解码 Babel 报文头（Magic `42`、Version `2`）与核心 TLV（`Hello`、`IHU`、`Router-Id`、`Next-Hop`、`Update` 含前缀压缩编码、`Route Request`、`Seqno Request`、`Ack Req/Ack`），严格处理 16 位序列号模 `65536` 比较；2）实现邻居表（基于 `Hello` 历史滑动窗口的 `rxcost` 与 `IHU` 双向链路代价 `txcost` 计算）、路由表、Source Table 可行距离更新与严格可行性判定；3）实现饥饿检测、`Seqno Request` 防重放缓存与逐跳转发、以及源路由器响应递增 `SeqNo` 触发快速重收敛，并在离散事件多节点网状仿真中每步断言全局转发表无任何环路。测试须覆盖链路权重剧烈抖动、多跳关键中继断开触发 `Seqno Request` 解除饥饿、16 位 `SeqNo` 回绕比较以及前缀压缩编解码往返一致。

## 实现

可导入包位于 `babel/`，仅依赖 Go 标准库（Go 1.22）。

- `codec.go`：Babel 头部、TLV 大端编解码、IPv4/IPv6 前缀压缩、Router-Id 推导、Link-local IPv6 8 字节接口标识编码。
- `seqno.go`：RFC 8966 / RFC 1982 的 16 位循环序列号比较与可行距离排序。
- `neighbor.go`：Hello 滑动窗口 `rxcost`、IHU `txcost` 与 `max(rxcost, txcost)` 双向链路代价。
- `source.go`：按 `(Prefix, RouterID)` 维护 Source Table 和严格可行性条件。
- `route.go`、`router.go`：路由表、可行性路由选择、饥饿检测与触发更新。
- `request.go`：Seqno Request 待决表、防重放/冗余抑制、逐跳反向转发和源端单步递增响应。

## 使用

```go
import "prescreen.local/ps-8fd6242c5a/babel"

r := babel.NewRouter(addr, routerID, babel.RouterConfig{})
r.Originate(netip.MustParsePrefix("10.0.0.0/8"))

wire, _ := babel.Encode(&babel.Packet{TLVs: []babel.TLV{
    babel.Hello{SeqNo: 1, Interval: 100},
    babel.RouterIDTLV{RouterID: routerID},
    babel.Update{AE: babel.AEIPv4, Flags: babel.UpdatePrefixFlag,
        Prefix: netip.MustParsePrefix("10.0.0.0/8"), Interval: 100,
        SeqNo: r.SeqNo, Metric: 0, RouterID: routerID},
}})

packet, _ := babel.Decode(wire, peerAddr)
for _, tlv := range packet.TLVs {
    if u, ok := tlv.(babel.Update); ok {
        r.ApplyUpdate(now, peerAddr, u)
    }
}
```

事件循环在链路代价变化后调用 `Router.RecomputeAll`，并在路由失效后调用
`Router.DrainStarvations` 发送返回的 `RequestAction`。源端收到请求时调用
`Router.HandleSeqNoRequest`，其返回值中的新 Update 应立即洪泛。

测试包含真实线格式 golden 字节、前缀压缩往返、序列号回绕、Hello/IHU
代价，以及逐事件断言无转发环的链路抖动和“关键中继断开 → 多跳 Seqno
Request → 源端递增 → 快速收敛”仿真。
