# OUCH 5.0 / SoupBinTCP 流式编解码组件

包路径：`prescreen.local/ps-145dccd366/ouch`

面向低延迟证券报单网关旁路审计场景的 Go 编解码库，处理 SoupBinTCP 封装下的
OUCH 5.0 交易流，支持半包/粘连、确定性拒绝定位与严格的单会话内存上界。

## 能力

- 入站报单：下单 `O`、改单（替换）`U`、撤单 `X`、修改 `M`。
- 出站回报：系统事件 `S`、接受 `A`、替换确认 `U`、成交 `E`、错单 `B`、
  撤销 `C`、拒绝 `J`、修改确认 `M`、优先级更新 `T`。
- 可选附录：`AppendageLength(2) + TagValue(Length(1)+Tag(1)+Value)`，
  支持标签白名单、单值长度上界、重复标签与截断检测。
- SoupBinTCP：`H/L/A/J/S/U/E/O` 包类型，控制包透传，数据包内嵌 OUCH 解析。
- 无恐慌：所有越界、非法类型、长度矛盾、未对齐残余均以 `Reject` 事件返回。
- 切分无关：整段、随机分片、逐字节喂入得到完全相同的事件序列与拒绝偏移。
- 内存受控：单会话半包缓冲默认不超过 4 MiB（`WithMaxBufferedBytes` 可调）。

## 快速接入

```go
import "prescreen.local/ps-145dccd366/ouch"

dec, err := ouch.NewDecoder(
    ouch.WithDirection(ouch.DirInbound),
    ouch.WithMaxBufferedBytes(4<<20),
)

// 每次从 TCP 读到一段字节后调用；解码器内部维护跨次半包状态。
dec.Feed(segment, func(e ouch.Event) {
    switch e.Kind {
    case ouch.KindMessage:
        switch m := e.Message.(type) {
        case *ouch.EnterOrder:
            // 审计下单
        case *ouch.CancelOrder:
            // 审计撤单
        }
    case ouch.KindFrame:
        // 心跳或透传控制包
    case ouch.KindReject:
        // e.Reject.Offset 为帧首绝对偏移，e.Reject.Err 为哨兵错误
    }
})
```

编码：

```go
wire, err := ouch.MarshalMessage(ouch.PacketSequencedData, &ouch.EnterOrder{
    UserRefNum: 1, Side: byte(ouch.SideBuy), Quantity: 100, Price: 250000,
})
```

## 测试与性能

- 全量测试：`go test ./...`
- 竞态检测：`go test -race ./...`
- 性能基准：`go test -bench=. -benchmem ./...`
- 吞吐下限断言（非 short 模式，要求 ≥ 250k 帧/秒）：`go test -run TestThroughputFloor -v`

单核混合报单流实测解码吞吐约百万帧/秒量级，远超 25 万帧/秒的验收线；
语句覆盖率约 97%。
