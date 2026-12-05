大规模容器集群节点上的 `kube-proxy` IPVS 模式需要将成千上万个 `Service`（`ClusterIP`、`NodePort`、`LoadBalancer`、`ExternalIP`）及其 `EndpointSlice` 增量翻译为内核 IPVS 虚拟服务（Virtual Server）、真实后端（Real Server）与伴随的 SNAT/伪装集合规则，同时保证端点滚动更新期间存量长连接不被粗暴掐断。请用 Go 标准库实现一个可嵌入节点网络代理的 IPVS 规则差异规划器与数据面模拟转发包。实现要点：1）多类型 Service 拓扑映射：精确处理双栈 IPv4/IPv6、同一 `Service` 多端口（TCP/UDP/SCTP）、`externalTrafficPolicy: Local`（仅向本节点上的健康端点转发并在本节点无端点时返回黑洞/不接收健康检查）与 `Cluster`（跨节点转发并标记需 SNAT 伪装）的差异；2）零中断增量差异协调（Reconcile Diff）与优雅终止（Graceful Termination）：对比期望拓扑与当前 IPVS 表生成最小有序变更指令集（`AddVS/UpdateVS/DelVS`、`AddRS/UpdateRS/DelRS`）；当某后端端点进入 `Terminating` 状态时，绝不立即删除其 Real Server，而是先将其权重设为 `0`（仅维持已有连接、不再接新连接），待活跃连接归零或终止宽限期满后再删除；3）支持加权轮询（WRR）、最少连接（LC）与带超时的 `ClientIP` 会话保持（Session Affinity）调度模拟，当保持目标变为不健康或权重为 0 时自动重选健康后端。测试须覆盖 `Local/Cluster` 流量策略差异、端点 `Terminating` 零权重平滑排空、大规模滚动更新最小 Diff 幂等收敛以及 `ClientIP` 会话保持超时与故障切换。

## 实现说明

纯 Go 标准库实现，位于 `ipvs/` 包：

- `ipvs/types.go` — Service/EndpointSlice 输入模型与 IPVS 表（VS/RS/伪装集合/健康检查）模型。
- `ipvs/planner.go` — 拓扑翻译：`Planner.BuildDesired` 将多类型 Service（ClusterIP/NodePort/LoadBalancer/ExternalIP）+ EndpointSlice 映射为期望 IPVS 表；处理双栈（按地址族匹配端点）、多端口多协议、`externalTrafficPolicy: Local`（仅本节点端点、无本节点端点时 VS 黑洞化并发布健康检查计数 0）与 `Cluster`（全量端点并标记 SNAT 伪装）。
- `ipvs/diff.go` — `Diff` 生成最小有序指令集（`AddVS/UpdateVS/AddRS/UpdateRS/DelRS/DelVS/AddMasq/DelMasq`），`Apply` 幂等执行；Terminating/消失的后端在宽限期内且活跃连接 > 0 时仅降权为 0，连接归零或宽限期满后才 `DelRS`。
- `ipvs/scheduler.go` — 平滑 WRR（等权时退化为 RR）与 LC 调度。
- `ipvs/dataplane.go` — 模拟数据面：conntrack 流表（存量连接在权重 0 后仍转发）、`ClientIP` 会话保持（带超时刷新、目标不健康时自动重选）、`DataPlane.Reconcile` 一键差异协调。

运行测试：

```sh
go test ./...
```
