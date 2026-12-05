大规模 API 网关集群如果在每次请求都同步访问中心限流服务，网络 RTT 会成为瓶颈；而纯本地固定切分配额在热点倾斜时又会造成严重误杀。请基于 Go 标准库实现一套可嵌入网关数据面与控制面的层级令牌桶配额租赁（Hierarchical Quota Lease）与自适应批量预取限流包。核心设计包括：1）树状层级配额模型（`Global -> Tenant -> Service -> Route`）：单次请求必须同时满足从叶子到根路径上全部节点的速率与突发容量约束，支持借用父节点闲置配额但绝不突破任意祖先硬上限，且当某层拒绝时已预扣的其他层令牌必须原子回滚不得泄漏；2）带租约 TTL 的批量令牌预取（Batch Lease）：各数据面节点维护本地缓存桶与消耗速率 EWMA 估算器，根据当前消耗速度与控制面 RTT 动态调整下次批量申请的令牌数与租约时长；租约到期未用完的令牌自动失效防跨窗口突发超发，节点优雅下线或流量骤降时支持提前归还剩余租约；3）多节点并发竞争与时钟偏移保护：控制面在无锁/细粒度锁下以纳秒级虚拟令牌桶精确签发租约，并针对高成本异构请求（如按 Token/字节加权扣费）实现不饿死小请求的预留排队或公平降级。单元测试须验证多层级原子扣减/回滚、热点节点动态抢占闲置配额、租约过期防超发以及多节点并发总吞吐严格收敛在全局配额误差容限内。

## 实现：`hql` 包

纯 Go 标准库实现，零第三方依赖，代码位于 `hql/`。

### 架构与文件

| 文件 | 职责 |
| --- | --- |
| `clock.go` | `Clock` 抽象、生产用 `SystemClock`（单调时钟）、测试用线程安全 `FakeClock` |
| `bucket.go` | 纳秒级惰性求值虚拟令牌桶，硬扣减/软扣减/归还钳制，桶级细粒度锁 |
| `tree.go` | `Global -> Tenant -> Service -> Route` 层级树、叶子→根原子扣减与回滚、父级闲置配额借用 |
| `lease.go` | 带 `ExpireAt`/`LocalExpireAt` 的批量租约，原子 CAS 消费、过期即拒付 |
| `controlplane.go` | 租约签发（支持部分签发）、提前归还、换租回收、过期 reaper、纳秒计费 |
| `dataplane.go` | 网关内嵌本地缓存、自适应批量预取、EWMA 速率/RTT、提前归还与优雅关闭 |
| `ewma.go` | 并发安全的 EWMA 与消耗速率（tokens/s）估算器 |
| `fairqueue.go` | SFQ 虚拟时间 + 令牌桶预留排队，大请求预留槽位、小请求不被饿死、超时公平降级 |

### 关键语义

- **层级原子性**：根节点与不可借用节点是硬上限，必须全额支付请求成本；任一层失败时按 LIFO 顺序回滚全部已扣令牌并撤销借用标记，`TestHierarchicalHardRejectRollsBackAtomically` 验证零泄漏。
- **借用不越界**：叶子先用本地配额，不足部分由可借用祖先垫付；热点路由可抢占同租户冷路由的闲置配额，但全局/子树硬节点永远不会透支（`TestBorrowPreemptsIdleSiblingWithoutBreakingAncestorCaps`）。
- **租约 TTL 与时钟偏移**：`LocalExpireAt = ExpireAt - SkewGuard`，数据面提前停发，控制面在真实到期点回收，归还受 `Burst` 钳制杜绝跨窗口突发（`TestLeaseExpiryPreventsCrossWindowBurst`）。
- **自适应预取**：批量 ≈ EWMA 速率 ×（覆盖窗口 + RTT），冷启动退化为最小批次；流量骤降或 `Close()` 时提前归还剩余租约。
- **并发收敛**：8 数据面节点 × 40 窗口的假时钟压测下，集群总吞吐落在全局配额包络内且利用率约 98%，并通过租约生命周期恒等式对账；真实时钟版本在 `-race` 下验证（`TestMultiNodeThroughputConverges*`）。
- **公平性**：`FairScheduler` 让 20 个小请求全部先于 500 权重的大请求被服务，超出 deadline 的请求被显式降级（`TestFairScheduler*`）。

### 快速上手

```go
tree, _ := hql.NewTree(hql.SystemClock{},
    hql.NodeConfig{ID: "root", Rate: 1000, Burst: 1000},
    hql.NodeConfig{ID: "tenant", ParentID: "root", Rate: 200, Burst: 200, Borrowable: true},
    hql.NodeConfig{ID: "route", ParentID: "tenant", Rate: 100, Burst: 100, Borrowable: true},
)
cp := hql.NewControlPlane(hql.ControlPlaneConfig{
    DefaultTTL: time.Second, SkewGuard: 50 * time.Millisecond,
}, tree)
cp.StartReaper(time.Second)
defer cp.Close()

dp := hql.NewDataPlane(hql.DataPlaneConfig{
    NodeID: "route", LeaseTTL: time.Second, CoverWindow: 200 * time.Millisecond,
}, cp) // *ControlPlane 直接实现 LeaseClient
defer dp.Close()

if dp.Allow(cost) { // 加权 cost 支持 float64（Token/字节）
    // 本地租约命中，无中心 RTT
}
```

### 测试

```bash
go test ./...            # 27 个测试
go test -race ./...      # 含真实时钟多节点竞争检测
go test -short ./...     # 跳过秒级真实时钟用例
```
