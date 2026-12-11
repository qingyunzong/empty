# Cyphal/CAN 流式编解码与重组包

面向自主移动机器人控制节点的 Go 包，提供 Cyphal/CAN 传输层多帧编解码、严格状态机校验和有界重组。包路径为模块根目录：

```go
import cyphal "prescreen.local/ps-9bda5bcfb9"
```

## 能力

- 尾字节 SOT/EOT/Toggle/TID 状态机：拒绝非法起止组合、错误翻转、无起始续帧和重复/缺失帧。
- Transfer-ID 隔离：上下文键为 `(会话标识, Transfer-ID)`；同一总线上不同 TID、不同源会话可交错传输而不会拼接载荷。
- CRC-16/CCITT-FALSE 跨帧校验：默认 `CRCAuto` 接收尾随 CRC，同时兼容 legacy 前缀布局；CRC 错误立即丢弃会话。
- 有界会话表：固定槽位与预分配载荷 arena；槽满时淘汰最久未用上下文，不扩张表、不静默溢出。
- 零恐慌拒绝：空帧、越界 CAN ID、超长/截断帧、短中间帧、断裂 Toggle、错误 TID、CRC 失配均返回可 `errors.Is` 判断的错误。
- 并发安全：`Reassembler` 与 `StreamDecoder` 的方法可被并发调用；`PushFunc` 为无分配热路径。
- 流式等价：`StreamDecoder` 最多保留一帧状态，整块、任意分片和逐字节喂入得到相同帧序列。

## 快速使用

```go
r, _ := cyphal.New(cyphal.Options{
    MaxPayload:   4096, // 应用载荷上限
    MaxTransfers: 16,   // 活跃多帧上下文上限
    MaxFrameData: 8,    // Classic CAN；CAN FD 可设为 64
})

frames, _ := cyphal.EncodeTransfer(canID, transferID, payload, 8)
for _, frame := range frames {
    transfer, err := r.Push(frame)
    if err != nil {
        // 畸形、截断、CRC 失配或状态机错误
        continue
    }
    if transfer != nil {
        // transfer.Payload 是私有副本，可安全保留
        consume(transfer.Payload)
    }
}
```

逐帧热路径可避免载荷复制：

```go
err := r.PushFunc(frame, func(t cyphal.Transfer) error {
    // t.Payload 仅在回调期间有效，且回调内不可重入 Reassembler
    return consume(t.Payload)
})
```

原始字节流使用以下稳定线格式（`AppendFrame`/`ReadFrame`）：

```
uint32 little-endian CAN ID | 1 byte DLC | DLC bytes (末字节为 tail byte)
```

```go
d, _ := cyphal.NewStreamDecoder(8)
err := d.FeedFunc(chunk, func(f cyphal.Frame) error {
    _, err := r.Push(cyphal.Frame{
        CANID: f.CANID,
        Data:  append([]byte(nil), f.Data...), // 如需跨回调保留
    })
    return err
})
```

## 默认布局与兼容性

- 接收端默认 `CRCAuto`：先校验尾随小端 CRC，再兼容前缀小端 CRC。
- `Encoder` 默认 `CRCTrailer`；需要输出 legacy 前缀布局时设置 `Encoder.Layout = cyphal.CRCPrefix`。
- 单帧传输按协议不携带 Transfer CRC；多帧传输校验应用载荷上的 CRC-16/CCITT-FALSE（初值 `0xFFFF`，多项式 `0x1021`）。
- `SessionKey` 仅剔除 CAN ID 的三个优先级位，其余会话标识位参与隔离。

## 资源与性能

- 默认实例：`MaxPayload=4096`、`MaxTransfers=16`，工作内存约 65 KiB，硬上限 `WorkingMemoryLimit = 128 KiB`。
- `New` 会拒绝预计工作内存超过 128 KiB 的配置；`WorkingMemoryBytes()` 可查询实例实际预分配量。
- 基准环境 `i7-1360P`、Go 1.27：单帧约 38–46 ns/帧（约 2200–2600 万帧/秒），多帧约 60–130 ns/帧，均 `0 allocs/op`。

验证命令：

```bash
go test ./...
go test -race ./...
go test -run '^$' -bench . -benchmem
```
