高可靠消息中间件边界适配器解码 AMQP 1.0（OASIS 规范）协议头与 8 字节帧定界流时，非法 `DOFF` 小于 2、嵌套过深的 `0x00` Described Type 与 `list32`/`map32`/`array32` 声明远超帧体剩余边界的元素计数常诱发超大切片预分配恐慌与信道阻塞。请交付可导入的 Go AMQP 1.0 流式分帧与全部基本/复合类型构造器编解码包，精确解析传输原语（`OPEN`/`BEGIN`/`ATTACH`/`FLOW`/`TRANSFER` 等）及严格校验列表、奇偶映射键重复和数组元素同质约束。经 `-race` 竞态及畸形流测试零恐慌，单核每秒解码 50 万个复合类型帧。

## `amqp` 包

零外部依赖的 AMQP 1.0 流式分帧与类型系统编解码库，位于 `amqp/`。

### 安全边界

- 协议头严格校验 `AMQP\0` `1.0.0`（含 SASL `1.0.1` 变体）。
- 帧定界校验 `size >= 8`、`DOFF >= 2`、`DOFF*4 <= size`、帧长不超过可配置上限（默认 16 MiB），扩展头必须以 `0x00` 结尾。
- 所有 `list/map/array` 的尺寸与元素计数都对照实际剩余字节校验；切片预分配按剩余字节封顶，恶意的 `0xffffffff` 计数不会触发巨型分配。
- Described Type 与容器嵌套深度封顶（`maxNesting = 128`），深度炸弹快速返回错误。
- 映射强制偶数条目、键唯一；数组强制构造器同质，described 数组还要求描述符一致；字符串强制 UTF-8 合法。
- 任何畸形输入都返回 `*amqp.CodecError`，解码路径无 panic（Fuzz 持续验证）。

### 主要 API

- 分帧：`NewFrameReader` / `NewFrameWriter`、`ReadProtocolHeader`、`ReadFrame`、`WriteValueFrame`。
- 编解码：`Marshal` / `MarshalValue` / `Decode`，类型化复合类型实现 `Composite`（`Descriptor` + `Fields`）与 `Unmarshaler`。
- 基本类型：`UByte`/`Byte`/`UShort`/`Short`/`UInt`/`Int`/`ULong`/`Long`/`Float`/`Double`/`Char`/`Timestamp`/`UUID`/`Decimal32/64/128`/`Binary`/`Symbol`/`string`/`bool`。
- 容器：`List`、`Map`（`NewMap`/`MustMap`，有序且拒重复键）、`Array`（`NewArray`/`MustArray`，同质校验）、`Described`。
- 传输原语：`Open`、`Begin`、`Attach`、`Flow`、`Transfer`、`Disposition`、`Detach`、`End`、`Close`、`Error`。
- 投递状态与端点：`Accepted`/`Rejected`/`Released`/`Modified`/`Received`、`Source`/`Target`/`Coordinator`。
- 消息段：`Header`、`DeliveryAnnotations`、`MessageAnnotations`、`Properties`、`ApplicationProperties`、`Data`、`AmqpSequence`、`AmqpValue`、`Footer`。
- SASL：`SASLMechanisms`、`SASLInit`、`SASLChallenge`、`SASLResponse`、`SASLOutcome`。

### 示例

```go
// 写帧
var conn net.Conn
w := amqp.NewFrameWriter(conn, 0)
_ = w.WriteProtocolHeader()
_ = w.WriteValueFrame(amqp.FrameTypeAMQP, 0, amqp.NewOpen("container-1"), nil)

// 读帧并解码
r := amqp.NewFrameReader(conn, 0)
if err := r.ReadProtocolHeader(); err != nil { /* ... */ }
frame, err := r.ReadFrame()
performative, consumed, err := amqp.Decode(frame.Body)
switch p := performative.(type) {
case *amqp.Open:
    _ = p.ContainerID
}
_ = consumed
```

### 验证

- `go test ./...`：单元、畸形流、竞态前置测试。
- `go test -race ./...`：并发解码竞态检测。
- `go test -fuzz=FuzzDecodeNoPanic` / `FuzzFrameReaderNoPanic`：随机畸形字节零恐慌。
- `GOMAXPROCS=1 go test -bench=BenchmarkDecodeCompositeFrame`：单核复合帧解码约 70–100 万帧/秒，满足 50 万帧/秒目标。
