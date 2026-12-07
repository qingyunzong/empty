多集群服务网格与联邦控制面在按 MCS API（`ServiceExport` / `ServiceImport`）规范将多个成员集群同名同命名空间的服务合并为统一 `clusterset.local` 服务视图时，不同成员集群申报的服务类型、端口协议与会话保持策略往往存在分歧，若缺乏确定性裁决与动态重选机制，会造成跨集群路由震荡或 DNS 解析冲突。请仅用 Go 标准库（零外部依赖）编写可导入的 MCS API 联邦聚合与冲突裁决包，供多集群控制面调谐器调用。

包须严格落实三项联邦合并契约：1）最老时间戳确定性属性裁决：对同一命名空间与服务名下的多份 `ServiceExport`，按 `creationTimestamp` 最早者优先、时间戳相同时按 `clusterID` 字典序决胜的规则确定胜出声明，裁决 `ClusterSetIP` 与 `Headless` 类型冲突、会话保持策略分歧以及同端口同协议下的 `name`/`appProtocol` 失配，同时为每个落败导出生成结构化 `Conflict` 状态条件并保留兼容端口的并集；2）成员退出与无残留重选：当原胜出集群撤销 `ServiceExport` 或心跳失联过期时，立即在剩余合法导出中重新执行确定性选举并重算全部状态条件与合成 `ServiceImport`，确保旧胜出者属性零残留；3）跨集群端点与 Headless 记录融合：汇总各成员集群就绪端点，针对 `Headless` 服务校验 `(clusterID, hostname)` 唯一性以防止 `<hostname>.<clusterid>.<svc>.<ns>.svc.clusterset.local` 记录碰撞，并输出整数权重守恒的跨集群拓扑端点视图。

编写覆盖时间戳平局决胜、多端口部分冲突、胜出集群撤回重选及 Headless 主机名冲突检测的 Go 单元测试。
