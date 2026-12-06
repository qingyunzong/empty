# PFC / ETS 无损以太网转发面仿真包

仅依赖 Go 标准库，可导入包路径：

```go
import "prescreen.local/ps-a1cb347bb9/pfc"
```

## 实现范围

- **IEEE 802.1Qbb PFC 编解码**：严格生成/校验 64 字节帧（含 4 字节 FCS）。DA 固定为 `01:80:c2:00:00:01`，EtherType `0x8808`，Opcode `0x0101`，2 字节 Class Enable Vector（仅低 8 位有效），8 组大端 16 位 Pause Time，26 字节零填充。FCS 使用 Ethernet CRC-32 并以小端字节序附加。
- **每 TC 独立入向水线**：8 个独立 `Buffer`，每个配置 `DepthBytes`、`XOFFBytes`、`XONBytes`、`HeadroomBytes`。越过 XOFF 触发 PAUSE；`DepthBytes+HeadroomBytes` 是硬接纳上限，headroom 专用于吸收 XOFF 后仍在链路上飞行的帧。
- **周期续传与 XON**：端口在 XOFF 有效期间按 `RefreshInterval`（默认暂停时长的一半）重发 PAUSE；占用降到 XON 时发送 `PauseTime=0` 的恢复帧。
- **每 TC 独立出向暂停计时器**：`PauseBank` 为 8 个 TC 分别维护绝对 deadline。新的 PAUSE 值替换当前倒计时（IEEE 802.3x/802.1Qbb 语义）；`PauseTime=0` 立即恢复。端口在高水位期间按半个暂停时长刷新，因此不会因计时器到期而提前恢复。
- **IEEE 802.1Qaz ETS**：按配置顺序检查严格优先级 TC；带宽组使用加权 DRR，百分比必须精确合计 100%，否则 `NewETS` 返回错误。DRR 使用字节 deficit，满载且持续有包时长期带宽占比精确收敛到配置值。
- **PFC Watchdog**：某 TC 连续暂停超过 `DetectionTime` 后，进入 `RecoveryTime` 恢复窗口，临时忽略该 TC 的后续 PAUSE 帧以打破环回死锁；恢复期间的丢包计入 `WatchdogStats.Drops`/`DropsByClass`。
- **离散事件仿真器**：`Fabric` 支持任意端口连接、环形拓扑、包注入、PFC 反向传播、链路时延、事件日志和逐端口/逐 TC 统计。

## 关键 API

| 功能 | 入口 |
| --- | --- |
| PFC 帧编解码 | `MarshalPFC`、`ParsePFC`、`PFCFrame` |
| 水线与 headroom | `NewBuffer`、`Buffer.Enqueue`、`Buffer.Dequeue` |
| 暂停计时器 | `NewPauseBank`、`PauseBank.ApplyClass` |
| Watchdog | `NewPauseReceiver`、`PauseReceiver.Receive`、`Tick` |
| ETS 调度 | `NewETS`、`ETS.Next` |
| 端到端仿真 | `NewFabric`、`AddPort`、`Connect`、`Inject`、`RunUntil` |

## 最小示例

```go
f, _ := pfc.NewFabric(pfc.FabricConfig{
    LinkRateBitsPerSec: 8_000_000_000,
    LinkDelay:          time.Microsecond,
    PFCDelay:           time.Microsecond,
    RecordEvents:       true,
})
buffers := pfc.UniformBufferConfig(100_000)
buffers[7] = pfc.BufferConfig{
    DepthBytes: 8_000, XOFFBytes: 3_000, XONBytes: 1_000,
    HeadroomBytes: 8_000, PauseQuanta: 200,
}
ets := pfc.ETSConfig{BandwidthGroup: []pfc.ClassShare{
    {Class: 3, Percent: 50}, {Class: 7, Percent: 50},
}}
_, _ = f.AddPort(pfc.PortConfig{ID: 0, Buffers: buffers, ETS: ets})
_, _ = f.AddPort(pfc.PortConfig{ID: 1, Buffers: buffers, ETS: ets,
    EgressRateBitsPerSec: 2_000_000_000})
_ = f.Connect(0, 1)
_ = f.Connect(1, -1)
_ = f.Inject(pfc.TrafficConfig{Port: 0, Class: 7, Packets: 40, Bytes: 1000, TTL: 2})
_ = f.Inject(pfc.TrafficConfig{Port: 0, Class: 3, Packets: 40, Bytes: 1000, TTL: 2})
f.RunUntil(5 * time.Millisecond)
```

`WatchdogConfig{Enabled: false}` 可关闭 watchdog；默认零值即关闭。

## 测试覆盖

运行：

```bash
go test ./...
go vet ./...
```

`pfc/fabric_test.go` 覆盖三项必需场景：

1. `TestSinglePriorityBackpressureZeroLossAndIsolation`：TC 7 拥塞反压，TC 3 在 TC 7 暂停期间继续转发；总丢包为 0，XOFF/XON/refresh 均发生。
2. `TestPFCRingDeadlockWatchdogBreaksCycle`：4 端口 PFC 环，事件日志观察到 4 个端口同时暂停形成死锁，4 个端口的 watchdog 均触发，恢复后队列排空并继续交付。
3. `TestETSWeightedDRRConvergesExactly`：10/20/30/40 带宽组在满载 1000 包后精确得到 100/200/300/400 包。

另有 PFC 帧字段/FCS/填充校验、水线与 headroom、暂停计时器、watchdog 状态机等单元测试。
